/*
 * render.c - the full driver mode of t550disp (WDDM 1.2 with memory, jobs and flips)
 *
 * WORK IN PROGRESS, off unless "Full" is set in the registry. Windows' graphics kernel hands out memory and sends
 * jobs. Copies, also turned and stretched ones, are done by the graphics chip (adreno.c), everything else by the
 * processor. In the emulator, where there is no such chip, the processor does it all; on the tablet this mode does
 * not start without the chip.
 *
 * The screen: Windows draws into its own picture memory (the "primary"). At the next beat after a change the chip
 * copies it into the buffer that is not shown and flip.c swaps the two, so the pictures are tear-free here too.
 * An upright picture that Windows swaps itself (the desktop's) is not copied: the display unit reads it where it is.
 * Windows hears that a picture is shown only when the display unit has taken it, because it draws into the one before.
 *
 * Memory: one block of contiguous physical memory is the only segment, because the Adreno 306 is used without its
 * page tables so far. Everything else stays in ordinary memory until Windows moves it in (paging jobs).
 *
 * Jobs: every DMA buffer carries its orders (OP) in the private data that Windows keeps with it. Submitted buffers
 * wait in a queue, one thread works through it and reports every finished fence. Windows' scheduler accepts these
 * messages only from a device with an interrupt (firmware v0.61): without one this mode does not start.
 */
#include "disp.h"
#include "adreno.h"
#include "draw.h"
#include "trial.h"
#include "../common/t550sig.h"
#ifdef T550_SIM
#include "sim.h"
#endif

#define R_TAG           'rD5T'
#define SEGMENT_ID      1
#define DMA_BYTES       0x10000
#define LIST_MAX        256             /* allocations per buffer */
#define DMA_USED        16              /* a buffer without a single byte would not be submitted */
#define PRIV_BYTES      (DMA_BYTES + T550_CMDS_MAX * 160)       /* a job becomes an order that is at most this much longer */
#define UPLOAD_BYTES    0x40000         /* at the end of the segment: what the drawing jobs of one buffer bring with them */
#define BORDER_TABLES   32              /* at its end: colours around textures (DrawBorders) */
#define ITEMS_BYTES     (UPLOAD_BYTES - BORDER_TABLES * DRAW_BORDER_BYTES)     /* before them: programs and numbers */
#define LISTS_BYTES     0x60000         /* behind it: lists of the chip for drawing with the depth test (draw.h, tiles), before them our own programs */
#define LISTS_AT        TILE_OWN_BYTES
#define BLANK_AT        (LISTS_BYTES - 0x1000)          /* at their end a page of zeros, for clearing by the chip */
#define LIST_WORDS      ((BLANK_AT - LISTS_AT - TILE_LIST_DRAW) / 4)            /* room for the drawing list */
#define QUEUE           64
#define THREADS         3
#define CHUNK           0x10000         /* most bytes per paging order: 16 pages */
#define VSYNC_100NS     166667
#define EARLY_US        300             /* the beat looks this much before the next refresh is expected */
#define TELL_US         150             /* Windows hears of a refresh so long after the display unit has taken the picture over */

/* ---- the first and the last calls from Windows, for the search of faults (registry Live\Trace) ---- */

#define TRACE_FIRST 48
#define TRACE_ALL   96
static struct { ULONG Call, Arg, Status; } g_Trace[TRACE_ALL];
static volatile LONG g_Traces;

/* Call: four letters */
static NTSTATUS T(ULONG Call, ULONG Arg, NTSTATUS Status)
{
    ULONG n = (ULONG)InterlockedIncrement(&g_Traces) - 1;

    if (n >= TRACE_ALL)
        n = TRACE_FIRST + (n - TRACE_FIRST) % (TRACE_ALL - TRACE_FIRST);
    g_Trace[n].Call = Call;
    g_Trace[n].Arg = Arg;
    g_Trace[n].Status = (ULONG)Status;
    return Status;
}

static VOID TracePut(HANDLE Key)
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, L"Trace");
    RegPut(Key, L"Traces", (ULONG)g_Traces);
    (VOID)ZwSetValueKey(Key, &n, 0, REG_BINARY, g_Trace, sizeof(g_Trace));
}

/* ---- what Windows keeps for us ---- */

typedef T550_ALLOC_INFO ALLOC_INFO;

typedef struct _ALLOC {
    ALLOC_INFO Info;
} ALLOC;

typedef struct _OPENED {                /* an allocation as one device sees it */
    ALLOC *Alloc;
} OPENED;

typedef struct _RCONTEXT {
    struct _RDEVICE *Device;
    ULONG            Number;            /* never 0; no two contexts of this start have the same one */
} RCONTEXT;

typedef struct _RDEVICE {
    SCREEN *Screen;
    HANDLE  Handle;
} RDEVICE;

static volatile LONG g_Contexts;

/* ---- orders ---- */

#define OP_COPY   1                     /* a rectangle from one allocation to another */
#define OP_FILL   2                     /* a rectangle in one colour */
#define OP_PAGEIN 3                     /* ordinary pages -> segment */
#define OP_PAGEOUT 4                    /* segment -> ordinary pages */
#define OP_MOVE   5                     /* inside the segment */
#define OP_SET    6                     /* bytes in the segment, with a 32 bit pattern */
#define OP_ITEM   7                     /* numbers or a program for the drawing orders after it */
#define OP_DRAW   8

typedef struct _OP {
    ULONG     Kind, Size;               /* Size: of this order, to the next one */
    ULONGLONG Src, Dst;                 /* physical addresses inside the segment */
    union {
        struct {
            ULONG SrcIndex, DstIndex;   /* in the allocation list; the addresses are filled in by Patch */
            ULONG SrcPitch, DstPitch, SrcW, SrcH, DstW, DstH;
            RECT  SrcRect, DstRect;     /* whole picture */
            RECT  Clip;                 /* part of DstRect to draw */
            ULONG Color, Rotation;
            ULONG SrcOffset, DstOffset; /* from the start of the allocation */
        } Rect;
        struct {
            ULONGLONG  Bytes;
            ULONG      Pattern, Pages;
            PFN_NUMBER Pfn[1];
        } Page;
    };
} OP;

/* these two begin like OP and are at least as long */
typedef struct _ITEM_OP {
    ULONG     Kind, Size;
    ULONGLONG Src, Dst;
    ULONG     Bytes;
    BOOLEAN   IsCode;
    DRAW_CODE Code;
    DECLSPEC_ALIGN(16) UCHAR Data[16];  /* Bytes bytes */
} ITEM_OP;

typedef struct _DRAW_OP {
    ULONG              Kind, Size;
    ULONGLONG          Src, Dst;        /* Dst: start of the target's allocation */
    ULONG              Tex[T550_TEXTURES];      /* of the textures' allocations */
    ULONG              Z;               /* start of the depth buffer's allocation */
    ULONG              Other[T550_TARGETS - 1];         /* of the further pictures' */
    T550_CMD_DRAW_DATA D;               /* and its textures and further pictures */
} DRAW_OP;

C_ASSERT(TRIAL_BYTES <= UPLOAD_BYTES && DEPTH_BYTES <= UPLOAD_BYTES && BENCH_BYTES <= UPLOAD_BYTES && DRAW_BEGIN_MAX + DRAW_WORDS_MAX <= AD_WORDS && LIST_WORDS > TILE_HEAD_MAX + 40 * DRAW_WORDS_MAX);
C_ASSERT(DMA_BYTES + T550_ITEMS_MAX * 256 <= ITEMS_BYTES);      /* whatever one buffer brings along has room, each piece at a multiple of 256 */
C_ASSERT(DRAW_BEGIN_MAX + TILE_BEGIN_MAX + TILE_ONE_MAX + (TILE_JOBS + 1) * TILE_PIECE + 3 <= AD_WORDS);     /* every tile fits into a list for the ring */
C_ASSERT(FIELD_OFFSET(ITEM_OP, Dst) == FIELD_OFFSET(OP, Dst) && FIELD_OFFSET(DRAW_OP, Dst) == FIELD_OFFSET(OP, Dst) && sizeof(DRAW_OP) >= sizeof(OP));
C_ASSERT(FIELD_OFFSET(ITEM_OP, Data) - sizeof(T550_CMD_ITEM_DATA) + 16 <= 160 && FIELD_OFFSET(DRAW_OP, D) <= 160 && sizeof(OP) <= 160);

typedef struct _JOB {
    ULONG     Fence, Bytes;
    UCHAR    *Ops;
    ULONGLONG AskedUs;                  /* when Windows gave it */
    ULONG     Owner;                    /* number of the program's context, 0 = Windows itself */
} JOB;

typedef struct _PLAN {                  /* the picture that is being timed */
    T550_KIND *Kind;                    /* NULL = none */
    ULONG     Way;                      /* 0 straight, 1 tiles */
    ULONGLONG Fixed, Areas, FromUs;     /* what it should take, in ns: whatever is drawn, for the whole areas; when it began */
} PLAN;

typedef struct _RENDER {
    /* the segment */
    UCHAR           *Mem;
    PHYSICAL_ADDRESS Pa;
    SIZE_T           Size;
    UCHAR           *Upload;            /* the block's last UPLOAD_BYTES bytes, behind the segment; only the chip reads them */
    ULONG            UploadPa;
    UCHAR           *Lists;             /* LISTS_BYTES bytes behind that */
    ULONG            ListsPa;
    BOOLEAN          Reserved;          /* belongs to t550pep, which took it at boot: never freed here */
    /* the queue; Spin also protects the fences and the preemption request */
    KSPIN_LOCK       Spin;
    JOB              Job[QUEUE];
    ULONG            Head, Tail;        /* Tail = next to do, Head = next free */
    ULONG            LastSubmitted, LastDone, PreemptFence;
    BOOLEAN          PreemptWanted, Busy, Stop, VsyncOn, Halted;
    KEVENT           Work, Quit, Idle;
    PVOID            Thread[THREADS];
    PMDL             Mdl;               /* describes the ordinary pages of one paging order */
    PVOID            MapVa;             /* reserved addresses to map them at */
    /* the screen */
    volatile LONGLONG Primary;          /* what is shown, in one number, because it changes at any time: see SHOW_* */
    volatile LONG    Dirty;             /* the primary has changed since it was last shown */
    BOOLEAN          WasFast;           /* the speed of the list that is running */
    BOOLEAN          NoDirect;          /* registry: always copy */
    ULONG            LastCopied;        /* the last picture that Windows was told about while buffers of ours were shown */
    ULONG            LastTaken, Directs, Late;      /* Late: refreshes that this driver slept through */
    volatile LONGLONG BeatUs;           /* when Windows got its last beat */
    ULONGLONG        FlipUs;            /* from a beat to the next picture from Windows, sum */
    ULONG            FlipTimes, JobTime[5];         /* JobTime: jobs up to 4, 8, 12, 17 ms and longer */
    /* the graphics chip; Chip.On says if it takes orders */
    BOOLEAN          HasChip;           /* this is the tablet: the chip was started */
    KEVENT           ChipLock;          /* one thread at a time */
    ULONG           *Pm4, *Pfp;         /* the microcode, kept for the way back from sleep */
    ADRENO           Chip;
    ULONG            ChipOps, CpuOps, Shows, LongestShowUs;
    /* counters for the report */
    ULONG            Jobs, Ops, Bad, Vsyncs, Flips, Preempts, Resets, Lost;
    ULONGLONG        PagedBytes;
    AD_COPY          Batch[AD_BATCH];   /* only for the worker thread */
    OP               FirstBad;          /* the first order that could not be done */
    /* drawing; only for the worker thread */
    ULONG            Draws, NoDraws, Restarts, HangValue;
    TRIAL_RESULT     Trial;
    /* drawing tile by tile through the chip's own memory: with the depth test, and where it is faster; only for the worker thread */
    BOOLEAN          HasTiles, NoTiles; /* its trial was right; registry: only for the depth test */
    BOOLEAN          CanBlank;          /* the chip clears memory, tried at the start */
    ULONG            Blanks, BlankKB;
    BOOLEAN          HasDepth, NoDepth; /* the same for the depth test; registry: never */
    volatile LONG    BenchWanted;       /* measure Cost before the next job: the speed of the chip has changed */
    DRAW_COST        Cost;
    ULONG            Straight;          /* the picture that goes straight into memory in this job, 0 = not decided yet */
    T550_KIND        Kind[T550_KINDS];
    ULONG            Kinds, KindClock;
    PLAN             Plan;
    LONGLONG         TileSavedUs;       /* what the tiles have saved, as far as it is known */
    ULONG            TileBlend;         /* pictures that went through the tiles only because of their transparent layers */
    BOOLEAN          TileOpen;          /* jobs are being collected for Tile */
    BOOLEAN          InTiles;           /* they are being drawn */
    ULONG            TileHangs;
    DEPTH_RESULT     DepthTrial;
    FORMAT_RESULT    FormatTrial;       /* what feature level 9.3 needs */
    DRAW_ITEM        Own[TILE_OWN];
    DRAW_TILES       Tile;
    TILE_JOB         TileList[TILE_JOBS];
    ULONG            Owner, TileOwner;  /* of this job; of what is left in the chip's own memory */
    ULONG            Unloaded;          /* tiles that did not have to be loaded */
    ULONG            TileRuns, TileJobs, Tiles, LongestTileUs;
    ULONGLONG        TileUs;
    /* where the time goes, in microseconds */
    ULONGLONG        CpuUs, JobUs, ShowUs, LastShow;
    ULONG            CpuFills, CpuCopies, CpuKB, LongestJobUs, Gap[5];      /* Gap: time between two pictures: up to 20, 37, 54, 100, 500 ms */
    T550_SLOW        Slow, Now;         /* the slowest job so far, and the one at work */
    /* pictures that came too late, 25 to 150 ms after the one before: what was it that took so long? */
    volatile LONGLONG DrawAsked, DrawDone;      /* the last job that drew something: given by Windows, done */
    ULONGLONG        CameUs, LateUs, LateAskUs, LateDrawUs;     /* LateUs = until Windows gave the job + drawing + the rest */
    PCALLBACK_OBJECT BeatCb, BoostCb;   /* signals for t550touch and t550plat (t550sig.h) */
    volatile LONG64  AskedUs;           /* when a picture's address was written into the display unit's registers */
    LONG64           JudgedUs;
    ULONG            TellEarly, LeadFixed;      /* told too early in a row; how often LeadUs was corrected */
    ULONG            LateTimes;
    ULONGLONG        KPixels, PsWork;   /* all jobs: 1024 pixels, and the same times the pixel program's length */
    BOOLEAN          MayFast;           /* t550plat has not taken its voltage back since the last question; ChipLock */
    BOOLEAN          NoFast, FastBad;   /* registry: always 266 MHz; it did not work at 400 */
    ULONG            FastTimes, FastWhy;
    LONG             DegC;
    T550_STAT        Stat[T550_STATS];  /* Spin protects it */
    T550_BAD         Untranslated[T550_BADS];   /* the same; written once */
    T550_LONG        Long[T550_LONGS];  /* the same */
    ULONG            Items, Uploaded, WordCount, LastTarget;
    BOOLEAN          Broken;            /* a program or numbers of this job are missing: nothing more of it is drawn */
    ULONG            Borders, Border[DRAW_BORDER_BYTES / 4];    /* tables of colours around textures in this job; the last one */
    DRAW_ITEM        Item[T550_ITEMS_MAX];
    ULONG            Words[AD_WORDS];
} RENDER;

/* address (whole pages below 4 GB), pitch in 128 bytes, how to turn it (D3DKMDT_VPPR_*); the size follows from the panel */
#define SHOW(Pa, Pitch, Turn)   ((LONGLONG)(ULONG)(Pa) | (LONGLONG)((Pitch) / 128) << 32 | (LONGLONG)(Turn) << 48)
#define SHOW_DIRECT             (1LL << 52)     /* the display unit can read it where it is */
#define SHOW_PA(v)              ((ULONG)(v))
#define SHOW_PITCH(v)           (((ULONG)((v) >> 32) & 0xFFFF) * 128)
#define SHOW_TURN(v)            ((ULONG)((v) >> 48) & 7)
#define SHOW_ROWS(s, v)         (SHOW_TURN(v) == D3DKMDT_VPPR_ROTATE90 || SHOW_TURN(v) == D3DKMDT_VPPR_ROTATE270 ? (s)->Info.Width : (s)->Info.Height)
#define SHOW_COLUMNS(s, v)      (SHOW_TURN(v) == D3DKMDT_VPPR_ROTATE90 || SHOW_TURN(v) == D3DKMDT_VPPR_ROTATE270 ? (s)->Info.Height : (s)->Info.Width)

/* ---- messages to Windows: at the interrupt's level, as from a real interrupt ---- */

typedef struct _NOTE {
    SCREEN *s;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA d;
} NOTE;

static BOOLEAN NoteSync(PVOID Context)
{
    NOTE *n = Context;

    n->s->Dxgk.DxgkCbNotifyInterrupt(n->s->Dxgk.DeviceHandle, &n->d);
    return n->s->Dxgk.DxgkCbQueueDpc(n->s->Dxgk.DeviceHandle);
}

static VOID Notify(NOTE *n)
{
    BOOLEAN r = FALSE;

    if (!NT_SUCCESS(n->s->Dxgk.DxgkCbSynchronizeExecution(n->s->Dxgk.DeviceHandle, NoteSync, n, 0, &r)))
        n->s->Render->Lost++;
}

/* ---- doing the orders ---- */

/* the bytes [Pa, Pa + Bytes) of the segment, or NULL if they are not all inside it */
static UCHAR *Seg(RENDER *R, ULONGLONG Pa, ULONGLONG Bytes)
{
    ULONGLONG base = (ULONGLONG)R->Pa.QuadPart;

    if (Pa < base || Bytes > R->Size || Pa - base > R->Size - Bytes)
        return NULL;
    return R->Mem + (Pa - base);
}

static BOOLEAN RectIn(const RECT *r, ULONG w, ULONG h)
{
    return r->left >= 0 && r->top >= 0 && r->left < r->right && r->top < r->bottom &&
           (ULONG)r->right <= w && (ULONG)r->bottom <= h;
}

static BOOLEAN DoRect(RENDER *R, const OP *o)
{
    UCHAR *d = Seg(R, o->Dst, (ULONGLONG)o->Rect.DstPitch * o->Rect.DstH), *f;
    const RECT *c = &o->Rect.Clip, *sr = &o->Rect.SrcRect, *dr = &o->Rect.DstRect;
    LONG x, y, sw, sh, dw, dh;

    if (!d || !RectIn(c, o->Rect.DstW, o->Rect.DstH))
        return FALSE;
    if (o->Kind == OP_FILL) {
        for (y = c->top; y < c->bottom; y++) {
            ULONG *p = (ULONG *)(d + (SIZE_T)y * o->Rect.DstPitch);

            for (x = c->left; x < c->right; x++)
                p[x] = o->Rect.Color;
        }
        return TRUE;
    }
    f = Seg(R, o->Src, (ULONGLONG)o->Rect.SrcPitch * o->Rect.SrcH);
    if (!f || !RectIn(sr, o->Rect.SrcW, o->Rect.SrcH) || dr->right <= dr->left || dr->bottom <= dr->top)
        return FALSE;
    sw = sr->right - sr->left;
    sh = sr->bottom - sr->top;
    dw = dr->right - dr->left;
    dh = dr->bottom - dr->top;
    if (o->Rect.Rotation == D3DKMDT_VPPR_IDENTITY && sw == dw && sh == dh) {
        const BOOLEAN up = o->Src == o->Dst && dr->top > sr->top;      /* a picture that moves down over itself */
        LONG k;

        for (k = c->top; k < c->bottom; k++) {
            y = up ? c->bottom - 1 - (k - c->top) : k;
            RtlMoveMemory(d + (SIZE_T)y * o->Rect.DstPitch + (SIZE_T)c->left * 4,
                          f + (SIZE_T)(y - dr->top + sr->top) * o->Rect.SrcPitch + (SIZE_T)(c->left - dr->left + sr->left) * 4,
                          (SIZE_T)(c->right - c->left) * 4);
        }
        return TRUE;
    }
    /* turned or stretched: for every pixel of the target the matching one of the source */
    for (y = c->top; y < c->bottom; y++) {
        ULONG *p = (ULONG *)(d + (SIZE_T)y * o->Rect.DstPitch);

        for (x = c->left; x < c->right; x++) {
            LONG u = x - dr->left, v = y - dr->top, a, b, aw, ah;

            switch (o->Rect.Rotation) {
            case D3DKMDT_VPPR_ROTATE90:  a = dh - 1 - v; b = u; aw = dh; ah = dw; break;
            case D3DKMDT_VPPR_ROTATE180: a = dw - 1 - u; b = dh - 1 - v; aw = dw; ah = dh; break;
            case D3DKMDT_VPPR_ROTATE270: a = v; b = dw - 1 - u; aw = dh; ah = dw; break;
            default:                     a = u; b = v; aw = dw; ah = dh; break;
            }
            a = sr->left + (LONG)((LONGLONG)a * sw / aw);
            b = sr->top + (LONG)((LONGLONG)b * sh / ah);
            p[x] = *(const ULONG *)(f + (SIZE_T)b * o->Rect.SrcPitch + (SIZE_T)a * 4);
        }
    }
    return TRUE;
}

static BOOLEAN DoPages(RENDER *R, const OP *o)
{
    UCHAR *seg = Seg(R, o->Kind == OP_PAGEIN ? o->Dst : o->Src, o->Page.Bytes), *va;
    ULONG n = o->Page.Pages;

    if (!seg || n == 0 || n > CHUNK / PAGE_SIZE || o->Page.Bytes > (ULONGLONG)n * PAGE_SIZE)
        return FALSE;
    MmInitializeMdl(R->Mdl, NULL, (SIZE_T)n * PAGE_SIZE);
    R->Mdl->MdlFlags |= MDL_PAGES_LOCKED;       /* Windows keeps them locked until the fence of this job */
    RtlCopyMemory(MmGetMdlPfnArray(R->Mdl), o->Page.Pfn, n * sizeof(PFN_NUMBER));
    va = MmMapLockedPagesWithReservedMapping(R->MapVa, R_TAG, R->Mdl, MmCached);
    if (!va)
        return FALSE;
    if (o->Kind == OP_PAGEIN)
        RtlCopyMemory(seg, va, (SIZE_T)o->Page.Bytes);
    else
        RtlCopyMemory(va, seg, (SIZE_T)o->Page.Bytes);
    MmUnmapReservedMapping(va, R_TAG, R->Mdl);
    R->PagedBytes += o->Page.Bytes;
    return TRUE;
}

static BOOLEAN DoOp(RENDER *R, const OP *o)
{
    UCHAR *a, *b;
    SIZE_T i;

    switch (o->Kind) {
    case OP_COPY:
    case OP_FILL:
        return DoRect(R, o);
    case OP_PAGEIN:
    case OP_PAGEOUT:
        return DoPages(R, o);
    case OP_MOVE:
        a = Seg(R, o->Src, o->Page.Bytes);
        b = Seg(R, o->Dst, o->Page.Bytes);
        if (!a || !b)
            return FALSE;
        RtlMoveMemory(b, a, (SIZE_T)o->Page.Bytes);
        return TRUE;
    case OP_SET:
        b = Seg(R, o->Dst, o->Page.Bytes);
        if (!b)
            return FALSE;
        for (i = 0; i + 4 <= o->Page.Bytes; i += 4)
            *(ULONG *)(b + i) = o->Page.Pattern;
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOLEAN StartChip(RENDER *R);

static ULONGLONG TimeUs(VOID)
{
    LARGE_INTEGER f, t = KeQueryPerformanceCounter(&f);

    return (ULONGLONG)t.QuadPart / (ULONGLONG)f.QuadPart * 1000000 + (ULONGLONG)t.QuadPart % (ULONGLONG)f.QuadPart * 1000000 / (ULONGLONG)f.QuadPart;
}

/* an order for the processor, with its time */
static BOOLEAN CpuOp(RENDER *R, const OP *o)
{
    const ULONGLONG t0 = TimeUs();
    const BOOLEAN   ok = DoOp(R, o);

    R->CpuUs += TimeUs() - t0;
    R->CpuOps++;
    if (o->Kind == OP_FILL || o->Kind == OP_COPY) {
        if (o->Kind == OP_FILL)
            R->CpuFills++;
        else
            R->CpuCopies++;
        R->CpuKB += (ULONG)(o->Rect.Clip.right - o->Rect.Clip.left) * (ULONG)(o->Rect.Clip.bottom - o->Rect.Clip.top) / 256;
    }
    return ok;
}

static VOID LockChip(RENDER *R)
{
    KeEnterCriticalRegion();
    (VOID)KeWaitForSingleObject(&R->ChipLock, Executive, KernelMode, FALSE, NULL);
}

static VOID UnlockChip(RENDER *R)
{
    (VOID)KeSetEvent(&R->ChipLock, IO_NO_INCREMENT, FALSE);
    KeLeaveCriticalRegion();
}

/* clearing as a copy: the empty line, stretched downwards; Pa and the length are multiples of a page */
static BOOLEAN Blank(RENDER *R, ULONG Pa, ULONG Rows, AD_COPY *c)
{
    RtlZeroMemory(c, sizeof(*c));
    c->Dst = Pa;
    c->Src = R->ListsPa + BLANK_AT;
    c->DstPitch = c->SrcPitch = PAGE_SIZE;
    c->DstW = c->SrcW = PAGE_SIZE / 4;
    c->DstH = Rows;
    c->SrcH = 1;
    c->DstRect.right = c->SrcRect.right = PAGE_SIZE / 4;
    c->DstRect.bottom = (LONG)Rows;
    c->SrcRect.bottom = 1;
    c->Clip = c->DstRect;
    c->Turn = D3DKMDT_VPPR_IDENTITY;
    return AdrenoCan(c);
}

/* an order in the chip's terms; FALSE = the processor has to do it */
static BOOLEAN ForChip(RENDER *R, const OP *o, AD_COPY *c)
{
    if (o->Kind == OP_SET) {            /* new surfaces start empty: 6 MB when a window opens, and all drawing waits for it */
        const ULONGLONG rows = o->Page.Bytes / PAGE_SIZE;

        if (!R->CanBlank || !R->Chip.On || o->Page.Pattern != 0 || rows < 4 || rows > 4096 || (o->Page.Bytes & (PAGE_SIZE - 1)) != 0 ||
            !Seg(R, o->Dst, o->Page.Bytes) || !Blank(R, (ULONG)o->Dst, (ULONG)rows, c))
            return FALSE;
        R->Blanks++;
        R->BlankKB += (ULONG)(rows * (PAGE_SIZE / 1024));
        return TRUE;
    }
    if (o->Kind != OP_COPY || !R->Chip.On || o->Rect.Rotation < 1 || o->Rect.Rotation > 4 ||
        o->Src == o->Dst ||             /* the chip has no order of pixels: a move over itself is the processor's */
        !Seg(R, o->Dst, (ULONGLONG)o->Rect.DstPitch * o->Rect.DstH) || !Seg(R, o->Src, (ULONGLONG)o->Rect.SrcPitch * o->Rect.SrcH))
        return FALSE;
    c->Dst = (ULONG)o->Dst;
    c->DstPitch = o->Rect.DstPitch;
    c->DstW = o->Rect.DstW;
    c->DstH = o->Rect.DstH;
    c->Src = (ULONG)o->Src;
    c->SrcPitch = o->Rect.SrcPitch;
    c->SrcW = o->Rect.SrcW;
    c->SrcH = o->Rect.SrcH;
    c->DstRect = o->Rect.DstRect;
    c->SrcRect = o->Rect.SrcRect;
    c->Clip = o->Rect.Clip;
    c->Turn = o->Rect.Rotation;
    return AdrenoCan(c);
}
C_ASSERT(D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE == T550_ALLOC_PRIMARY);
C_ASSERT(D3DKMDT_VPPR_IDENTITY == 1 && D3DKMDT_VPPR_ROTATE90 == 2 && D3DKMDT_VPPR_ROTATE180 == 3 && D3DKMDT_VPPR_ROTATE270 == 4);

/* the collected copies; if the chip fails, the processor repeats them: they only read their sources */
static VOID ChipRun(RENDER *R, const AD_COPY *c, const OP *const *o, ULONG n)
{
    BOOLEAN ok;
    ULONG   i;

    if (n == 0)
        return;
    LockChip(R);
    ok = AdrenoCopy(&R->Chip, c, n);
    UnlockChip(R);
    if (ok) {
        R->ChipOps += n;
        return;
    }
    for (i = 0; i < n; i++) {
        if (!CpuOp(R, o[i]) && R->Bad++ == 0)
            R->FirstBad = *o[i];
    }
}

#ifdef T550_SIM
static UCHAR *SimMem(PVOID Context, unsigned int Pa, unsigned int Bytes)
{
    RENDER *R = Context;

    if (Pa >= R->UploadPa && Bytes <= UPLOAD_BYTES && Pa - R->UploadPa <= UPLOAD_BYTES - Bytes)
        return R->Upload + (Pa - R->UploadPa);
    if (Pa >= R->ListsPa && Bytes <= LISTS_BYTES && Pa - R->ListsPa <= LISTS_BYTES - Bytes)
        return R->Lists + (Pa - R->ListsPa);
    return Seg(R, Pa, Bytes);
}
#endif

/* the chip did not end a list in time and was switched off: once more from the start, but not for ever */
static VOID Restart(RENDER *R)
{
    R->HangValue = R->Chip.WhyValue;
    R->FastBad = R->FastBad || R->WasFast;
    if (R->Chip.LeftOn || R->Restarts >= 3)
        return;
    R->Restarts++;
    (VOID)StartChip(R);
}

#ifdef T550_SIM
static BOOLEAN SimList(RENDER *R, const ULONG *Words, ULONG N)
{
    static SIM  sim;
    const char *why;

    sim.Mem = SimMem;
    sim.Context = R;
    why = SimRun(&sim, (const unsigned int *)Words, N);
    if (why)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "t550sim: %s\n", why);
    return why == NULL;
}
#endif

/* for the trial at the start: nobody else uses the chip yet */
static BOOLEAN TrialRun(PVOID Context, const ULONG *Words, ULONG N)
{
    RENDER *R = Context;

#ifdef T550_SIM
    if (!R->HasChip)
        return SimList(R, Words, N);
#endif
    return AdrenoRun(&R->Chip, Words, N);
}

/* sends the collected drawing commands */
static VOID DrawRun(RENDER *R)
{
    BOOLEAN ok;

    if (R->WordCount == 0)
        return;
    LockChip(R);
    R->WasFast = R->Chip.Fast;
    ok = AdrenoRun(&R->Chip, R->Words, R->WordCount);
    if (!ok && R->Chip.Why == AD_HANG) {
        if (R->InTiles) {               /* not a second time: from now on straight into memory */
            R->HasTiles = R->HasDepth = FALSE;
            R->TileHangs++;
        }
        Restart(R);
    }
    UnlockChip(R);
#ifdef T550_SIM
    if (!R->HasChip)
        ok = SimList(R, R->Words, R->WordCount);
#endif
    if (!ok)
        R->NoDraws++;
    R->WordCount = 0;
}

/* draws the collected jobs with the depth test: for every tile the same lists */
static VOID Learn(RENDER *R);

static VOID TileRun(RENDER *R)
{
    const ULONGLONG t0 = TimeUs();
    ULONG           pa[TILE_LISTS], words[TILE_LISTS], tile = 0, n;

    if (!R->TileOpen)
        return;
    R->TileOpen = FALSE;
    DrawTilesLists(R->Lists + LISTS_AT, R->ListsPa + LISTS_AT, &R->Tile, pa, words);
    R->InTiles = TRUE;
    while ((n = DrawTilesRing(R->Words, AD_WORDS, &R->Tile, &tile, pa, words)) != 0) {
        R->WordCount = n;
        DrawRun(R);
    }
    R->InTiles = FALSE;
    Learn(R);
    R->TileRuns++;
    R->Tiles += R->Tile.Drawn;
    R->Unloaded += R->Tile.Unloaded;
    R->TileOwner = R->Owner;
    n = (ULONG)(TimeUs() - t0);
    R->TileUs += n;
    R->LongestTileUs = max(R->LongestTileUs, n);
}

/*
 * Which way is faster for the picture that o begins? The clip rectangles of its jobs are only an upper limit of what they
 * draw: Windows often gives the whole screen for a narrow strip. But pictures of the same kind come again and again (60
 * times a second). The time that one takes tells which part of these areas is really drawn (Part), and with that what the
 * other way would take. If this may be of use, the other way is tried once, and then the measured times decide.
 */
#define CORNER_NS   25                  /* per corner: about ten steps of the chip */
#define WHOLE       256

static T550_KIND *KindOf(RENDER *R, ULONG Key)
{
    T550_KIND *k = &R->Kind[0];
    ULONG      i;

    for (i = 0; i < ARRAYSIZE(R->Kind); i++) {
        if (R->Kind[i].Key == Key && R->Kind[i].Used != 0) {
            k = &R->Kind[i];
            break;
        }
        if (R->Kind[i].Used < k->Used)
            k = &R->Kind[i];            /* else the one that was not needed for the longest time */
    }
    if (i == ARRAYSIZE(R->Kind)) {
        RtlZeroMemory(k, sizeof(*k));
        k->Key = Key;
        k->Part = WHOLE;
        R->Kinds++;
    }
    k->Used = ++R->KindClock;
    return k;
}

/* the picture that is being timed is complete, or something else follows: what does its time say? */
static VOID Learn(RENDER *R)
{
    PLAN      *p = &R->Plan;
    T550_KIND *k = p->Kind;
    ULONGLONG  ns, part;
    unsigned int *us;

    if (!k)
        return;
    p->Kind = NULL;
    DrawRun(R);
    ns = (TimeUs() - p->FromUs) * 1000 + 1;
    us = &k->Us[p->Way];
    *us = *us != 0 ? (3 * *us + (ULONG)(ns / 1000)) / 4 : (ULONG)(ns / 1000);
    *us = max(*us, 1);
    part = ns <= p->Fixed ? 0 : (ns - p->Fixed) * WHOLE / max(p->Areas, 1);
    part = min(part, WHOLE);
    k->Part = k->Known ? (3 * k->Part + (ULONG)part) / 4 : (ULONG)part;
    k->Known++;
}

/* looks at all orders for the same picture in this buffer (up to End). *Deep: one of them needs the depth buffer, then there is no choice */
static BOOLEAN WantTiles(RENDER *R, const DRAW_OP *o, const UCHAR *End, BOOLEAN *Deep)
{
    const UCHAR  *p = (const UCHAR *)o;
    ULONGLONG     fixed[2] = {0}, areas[2] = {0}, ns[2];        /* straight, tiles */
    ULONG         key = 0, i;
    T550_BOX      box = o->D.Clip, solid = {0, 0, 0, 0};
    DRAW_TILES    t;
    T550_KIND    *kind;
    ULONG         way, kpixels = 0;
    const BOOLEAN can = !R->NoTiles && DrawTilesFor(&t, &o->D, (ULONG)o->Dst, 0, FALSE, R->Own, NULL);

    *Deep = FALSE;
    R->Plan.Kind = NULL;
    while (p < End && (SIZE_T)(End - p) >= sizeof(OP)) {
        const DRAW_OP *q = (const DRAW_OP *)p;
        const T550_CMD_DRAW_DATA *d = &q->D;
        ULONGLONG job;
        ULONG     w, h;

        if (q->Size < sizeof(OP) || q->Size > (SIZE_T)(End - p))
            break;
        p += q->Size;
        if (q->Kind == OP_ITEM)
            continue;
        if (q->Kind != OP_DRAW || d->More != 0 || q->Dst + d->Offset != o->Dst + o->D.Offset || d->Width != o->D.Width || d->Height != o->D.Height || d->Format != o->D.Format)
            break;
        if (R->HasDepth && DrawDepth(d)) {
            *Deep = TRUE;
            return TRUE;
        }
        if (!can)
            continue;
        /* a job that hides everything so far: in the tiles that is not drawn at all, and nothing has to be loaded there */
        if (d->Solid.Left < d->Solid.Right && d->Solid.Left <= box.Left && d->Solid.Top <= box.Top && d->Solid.Right >= box.Right && d->Solid.Bottom >= box.Bottom && !DrawBlends(d)) {
            fixed[1] = areas[1] = 0;
            solid = d->Solid;
        }
        w = (ULONG)(d->Clip.Right - d->Clip.Left);
        h = (ULONG)(d->Clip.Bottom - d->Clip.Top);
        job = R->Cost.Job + (ULONGLONG)d->Count * CORNER_NS;    /* once more in every tile */
        kpixels += w * h / 1024;
        fixed[0] += job;
        fixed[1] += job * DrawTilesCount(&t, &d->Clip);
        areas[0] += (ULONGLONG)w * h * (DrawBlends(d) ? R->Cost.Blend : R->Cost.Opaque) / 1024;
        areas[1] += (ULONGLONG)w * h * R->Cost.Layer / 1024;
        box.Left = min(box.Left, d->Clip.Left);
        box.Top = min(box.Top, d->Clip.Top);
        box.Right = max(box.Right, d->Clip.Right);
        box.Bottom = max(box.Bottom, d->Clip.Bottom);
        key = (key ^ (w / 64 | h / 64 << 8 | (ULONG)DrawBlends(d) << 16 | (ULONG)d->Textures << 17 | min(d->Count / 32, 255u) << 24)) * 0x01000193;
    }
    if (!can || fixed[0] + areas[0] < 1000000)  /* below 1 ms it does not matter */
        return FALSE;
    fixed[1] += (ULONGLONG)DrawTilesCount(&t, &box) * (R->Cost.Tile - (solid.Left <= box.Left && solid.Top <= box.Top && solid.Right >= box.Right && solid.Bottom >= box.Bottom ? R->Cost.Load : 0));
    kind = KindOf(R, key);
    kind->Seen++;
    kind->KPixels = kpixels;
    for (i = 0; i < 2; i++)
        ns[i] = kind->Us[i] != 0 ? (ULONGLONG)kind->Us[i] * 1000 : fixed[i] + areas[i] * kind->Part / WHOLE;
    way = ns[1] + (kind->Us[1] == 0 ? ns[1] / 8 : 0) < ns[0];
    if (kind->Seen % 1024 == 0)
        kind->Us[!way] = 0;             /* too old by now */
    else if (kind->Seen % 16 == 0 && kind->Us[!way] == 0 && kind->Us[way] != 0 && ns[!way] < 3 * ns[way])
        way = !way;                     /* once, to be sure */
    if (way)
        R->TileSavedUs += (LONGLONG)(ns[0] - ns[1]) / 1000;
    else if (kind->Us[0] != 0 && kind->Seen % 32 != 0)
        return FALSE;                   /* timing it costs a little, too: only now and then */
    DrawRun(R);                         /* what came before it */
    R->Plan.Kind = kind;
    R->Plan.Way = way;
    R->Plan.Fixed = fixed[way];
    R->Plan.Areas = areas[way];
    R->Plan.FromUs = TimeUs();
    return way != 0;
}

/* draws what was collected so far, in the middle of a picture */
static VOID DrawNow(RENDER *R)
{
    if (R->TileOpen) {
        R->Plan.Kind = NULL;            /* only a part of the picture: its time says nothing */
        TileRun(R);
    }
    DrawRun(R);
}

/* a job for the tiles; the first one opens them. FALSE = draw it straight into memory, without a depth test */
static BOOLEAN TileJob(RENDER *R, const DRAW_OP *o, const UCHAR *End, ULONG Border)
{
    ULONG *list = (ULONG *)(R->Lists + LISTS_AT + TILE_LIST_DRAW);
    const ULONG target = (ULONG)o->Dst + o->D.Offset;
    const BOOLEAN depth = DrawDepth(&o->D);
    BOOLEAN deep;

    if (R->TileOpen && (R->Tile.Words > LIST_WORDS - DRAW_WORDS_MAX || R->Tile.Jobs == TILE_JOBS))
        DrawNow(R);
    if (R->TileOpen && (o->D.More != 0 || !DrawTilesSame(&R->Tile, &o->D, (ULONG)o->Dst, o->Z)))
        TileRun(R);
    if (!R->TileOpen) {
        if (R->LastTarget != target) {
            Learn(R);
            R->Straight = 0;
        }
        if (!R->HasTiles || (depth && !R->HasDepth) || (R->Straight == target && !depth) || o->D.More != 0)     /* several pictures: only straight, without a depth test */
            return FALSE;
        if (!WantTiles(R, o, End, &deep)) {
            R->Straight = target;       /* the rest of this picture, too */
            return FALSE;
        }
        DrawRun(R);                     /* what came before it */
        if (!DrawTilesFor(&R->Tile, &o->D, (ULONG)o->Dst, o->Z, deep, R->Own, R->TileList))
            return FALSE;
        R->Straight = 0;
        R->TileBlend += !deep;
        R->Tile.Trust = R->Owner != 0 && R->Owner == R->TileOwner;   /* no program may see what another one has drawn */
        DrawTilesHead(list, &R->Tile);
        R->TileOpen = TRUE;
    }
    DrawTilesJob(list, &R->Tile, &o->D, R->Item, o->Tex, Border);
    R->TileJobs++;
    return TRUE;
}

/* numbers or a program: into the memory that only the chip reads, for the drawing orders of the same buffer */
static BOOLEAN DoItem(RENDER *R, const ITEM_OP *o)
{
    const ULONG at = (R->Uploaded + 255) & ~255u;
    DRAW_ITEM  *i;

    if (R->Broken || R->Items >= T550_ITEMS_MAX || o->Bytes > ITEMS_BYTES || at > ITEMS_BYTES - o->Bytes) {
        R->Broken = TRUE;
        return FALSE;
    }
    i = &R->Item[R->Items++];
    i->Data = o->Data;
    i->Bytes = o->Bytes;
    i->Pa = R->UploadPa + at;
    i->IsCode = o->IsCode;
    i->Code = o->Code;
    RtlCopyMemory(R->Upload + at, o->Data, o->Bytes);
    R->Uploaded = at + o->Bytes;
    return TRUE;
}

/* for the report: what the slowest job consists of */
static VOID NoteDraw(RENDER *R, const DRAW_OP *o)
{
    const T550_CMD_DRAW_DATA *d = &o->D;
    const T550_TEXTURE       *t = (const T550_TEXTURE *)(d + 1);
    const ULONG w = (ULONG)max(d->Clip.Right - d->Clip.Left, 0), h = (ULONG)max(d->Clip.Bottom - d->Clip.Top, 0);
    const ULONG ps = d->PsCode < R->Items ? R->Item[d->PsCode].Code.Units : 0, k = w * h / 1024;
    const BOOLEAN fresh = R->Now.Draws == 0 || R->LastTarget != (ULONG)o->Dst + d->Offset;
    const ULONG i = R->Now.Draws++;

    R->Now.KPixels += k;
    R->Now.Targets += fresh;
    R->KPixels += k;
    R->PsWork += (ULONGLONG)k * ps * 4;
    if (i >= T550_SLOW_DRAWS)
        return;
    R->Now.Draw[i].W = (USHORT)d->Width;
    R->Now.Draw[i].H = (USHORT)d->Height;
    R->Now.Draw[i].ClipW = (USHORT)w;
    R->Now.Draw[i].ClipH = (USHORT)h;
    R->Now.Draw[i].TexW = d->Textures ? (USHORT)t->Width : 0;
    R->Now.Draw[i].TexH = d->Textures ? (USHORT)t->Height : 0;
    R->Now.Draw[i].Count = (USHORT)min(d->Count, 0xFFFF);
    R->Now.Draw[i].Textures = d->Textures;
    R->Now.Draw[i].NewTarget = fresh;
    R->Now.Draw[i].VsUnits = (USHORT)(d->VsCode < R->Items ? R->Item[d->VsCode].Code.Units : 0);
    R->Now.Draw[i].PsUnits = (USHORT)ps;
    R->Now.Draw[i].Blend = d->BlendControl;
}

static BOOLEAN DoDraw(RENDER *R, const DRAW_OP *o, const UCHAR *End)
{
    const T550_TEXTURE *t = (const T550_TEXTURE *)(&o->D + 1);
    ULONG               i, border = 0, table[DRAW_BORDER_BYTES / 4];

    /* the places come from Windows; the sizes were compared with the allocations when the job was made */
    if (R->Broken || !Seg(R, o->Dst, DrawTargetEnd(&o->D)) || (o->D.ZFormat != 0 && !Seg(R, o->Z, DrawDepthEnd(&o->D))))
        return FALSE;
    for (i = 0; i < o->D.Textures; i++) {
        if (!Seg(R, o->Tex[i], DrawTextureEnd(&t[i])))
            return FALSE;
    }
    for (i = 0; i < o->D.More; i++) {
        if (!Seg(R, o->Other[i], DrawOtherEnd(&o->D, i)))
            return FALSE;
    }
    if (o->D.Textures != 0 && DrawBorders(&o->D, table)) {
        if (R->Borders == 0 || !RtlEqualMemory(R->Border, table, sizeof(table))) {      /* mostly the same one as before */
            if (R->Borders == BORDER_TABLES) {
                DrawNow(R);             /* nobody reads them any more after that */
                R->Borders = 0;
            }
            RtlCopyMemory(R->Upload + ITEMS_BYTES + R->Borders * DRAW_BORDER_BYTES, table, sizeof(table));
            RtlCopyMemory(R->Border, table, sizeof(table));
            R->Borders++;
        }
        border = R->UploadPa + ITEMS_BYTES + (R->Borders - 1) * DRAW_BORDER_BYTES;
    }
    if (TileJob(R, o, End, border)) {
        NoteDraw(R, o);
        R->LastTarget = (ULONG)o->Dst + o->D.Offset;
        R->Draws++;
        return TRUE;
    }
    if (R->WordCount > AD_WORDS - DRAW_SYNC_MAX - DRAW_WORDS_MAX)
        DrawRun(R);
    if (R->WordCount == 0)
        R->WordCount = DrawBegin(R->Words);
    else if (R->LastTarget != (ULONG)o->Dst + o->D.Offset)      /* perhaps the last target is a texture now */
        R->WordCount += DrawSync(R->Words + R->WordCount);
    NoteDraw(R, o);
    R->LastTarget = (ULONG)o->Dst + o->D.Offset;
    R->WordCount += DrawWords(R->Words + R->WordCount, &o->D, R->Item, (ULONG)o->Dst, o->Tex, o->Other, border);
    R->Draws++;
    return TRUE;
}

static VOID DoJob(const SCREEN *s, const JOB *j)
{
    RENDER    *R = s->Render;
    AD_COPY   *batch = R->Batch;
    const OP  *from[AD_BATCH];
    ULONG at = 0, n = 0;
    const LONGLONG  show = R->Primary;
    const ULONGLONG shown = SHOW_PA(show), shownbytes = (ULONGLONG)SHOW_PITCH(show) * SHOW_ROWS(s, show);
    BOOLEAN dirty = FALSE;

    C_ASSERT(AD_WORDS > DRAW_BEGIN_MAX + DRAW_SYNC_MAX + DRAW_WORDS_MAX);
    R->Items = R->Uploaded = R->WordCount = 0;
    R->TileOpen = FALSE;
    R->Straight = R->LastTarget = R->Borders = 0;
    R->Owner = j->Owner;
    R->Broken = FALSE;
    R->Plan.Kind = NULL;
    RtlZeroMemory(&R->Now, sizeof(R->Now));
    while (j->Bytes - at >= sizeof(OP)) {
        const OP *o = (const OP *)(j->Ops + at);

        if (o->Size < sizeof(OP) || o->Size > j->Bytes - at) {
            R->Bad++;
            break;
        }
        if (o->Kind != OP_PAGEOUT && o->Kind != OP_ITEM && shown != 0) {
            const ULONGLONG bytes = o->Kind == OP_DRAW ? DrawTargetEnd(&((const DRAW_OP *)o)->D) :
                                    o->Kind == OP_COPY || o->Kind == OP_FILL ? (ULONGLONG)o->Rect.DstPitch * o->Rect.DstH : o->Page.Bytes;

            if (o->Dst < shown + shownbytes && o->Dst + bytes > shown)
                dirty = TRUE;
        }
        if (o->Kind == OP_ITEM || o->Kind == OP_DRAW) {
            ChipRun(R, batch, from, n); /* in the order given */
            n = 0;
            if (!(o->Kind == OP_ITEM ? DoItem(R, (const ITEM_OP *)o) : DoDraw(R, (const DRAW_OP *)o, j->Ops + j->Bytes)) && R->Bad++ == 0)
                R->FirstBad = *o;
            R->Ops++;
            at += o->Size;
            continue;
        }
        TileRun(R);
        Learn(R);
        DrawRun(R);
        if (ForChip(R, o, &batch[n])) {
            from[n++] = o;
            if (n == AD_BATCH) {
                ChipRun(R, batch, from, n);
                n = 0;
            }
        } else {
            ChipRun(R, batch, from, n); /* in the order given */
            n = 0;
            if (!CpuOp(R, o) && R->Bad++ == 0)
                R->FirstBad = *o;
        }
        R->Ops++;
        at += o->Size;
    }
    ChipRun(R, batch, from, n);
    TileRun(R);
    Learn(R);
    DrawRun(R);
    if (dirty)
        (VOID)InterlockedExchange(&R->Dirty, 1);
}

/* the chip has got its full speed: is drawing through its own memory still right, and what does it cost now? About 20 ms, in the memory of the jobs' data */
static VOID Bench(RENDER *R)
{
    DEPTH_RESULT d;
    BOOLEAN      ok;

    if (!InterlockedExchange(&R->BenchWanted, 0) || !R->HasTiles || (R->HasChip && !R->Chip.On))
        return;
    LockChip(R);
    ok = DepthTrial(R->Upload, R->UploadPa, R->Lists + LISTS_AT, R->ListsPa + LISTS_AT, R->Own, R->Words, AD_WORDS, TrialRun, R, &d);
    if (d.Good < R->DepthTrial.Good) {  /* worse than at the start */
        R->DepthTrial = d;
        R->HasTiles = d.Good >= DEPTH_LAYERS;
        R->HasDepth = FALSE;
    }
    if (R->HasTiles && (ok || d.Hang == 0))
        (VOID)DrawBench(R->UploadPa, R->Lists + LISTS_AT, R->ListsPa + LISTS_AT, R->Own, R->Words, AD_WORDS, TrialRun, R, TimeUs, &R->Cost);
    if (R->HasChip && !R->Chip.On && R->Chip.Why == AD_HANG)
        Restart(R);
    UnlockChip(R);
}

/* ---- the queue ---- */

static VOID Worker(PVOID Context)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;
    KLOCK_QUEUE_HANDLE q;
    NOTE n;
    JOB j;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    for (;;) {
        (VOID)KeWaitForSingleObject(&R->Work, Executive, KernelMode, FALSE, NULL);
        for (;;) {
            RtlZeroMemory(&n, sizeof(n));
            n.s = s;
            KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
            if (R->Stop) {
                KeReleaseInStackQueuedSpinLock(&q);
                PsTerminateSystemThread(STATUS_SUCCESS);
            }
            if (R->PreemptWanted) {     /* everything that has not begun goes back to Windows */
                R->PreemptWanted = FALSE;
                R->Tail = R->Head;
                R->Preempts++;
                n.d.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
                n.d.DmaPreempted.PreemptionFenceId = R->PreemptFence;
                n.d.DmaPreempted.LastCompletedFenceId = R->LastDone;
                KeReleaseInStackQueuedSpinLock(&q);
                Notify(&n);
                continue;
            }
            if (R->Tail == R->Head || R->Halted) {
                R->Busy = FALSE;
                KeSetEvent(&R->Idle, IO_NO_INCREMENT, FALSE);
                KeReleaseInStackQueuedSpinLock(&q);
                break;
            }
            j = R->Job[R->Tail++ % QUEUE];
            R->Busy = TRUE;
            KeClearEvent(&R->Idle);
            KeReleaseInStackQueuedSpinLock(&q);

            Bench(R);
            {
                const ULONGLONG t0 = TimeUs();
                ULONGLONG       us;

                DoJob(s, &j);
                us = TimeUs() - t0;
                R->JobUs += us;
                R->LongestJobUs = max(R->LongestJobUs, (ULONG)us);
                if (us > R->Slow.Us && R->Now.Draws != 0) {     /* a torn picture of it in the report does no harm */
                    R->Slow = R->Now;
                    R->Slow.Us = (ULONG)us;
                }
                R->JobTime[us < 4000 ? 0 : us < 8000 ? 1 : us < 12000 ? 2 : us < 17000 ? 3 : 4]++;
                if (R->Now.Draws != 0) {
                    (VOID)InterlockedExchange64(&R->DrawAsked, (LONGLONG)j.AskedUs);
                    (VOID)InterlockedExchange64(&R->DrawDone, (LONGLONG)TimeUs());
                }
            }
            KeMemoryBarrier();
            R->Jobs++;

            KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
            if (R->Halted) {            /* Windows has given up on this job meanwhile */
                KeReleaseInStackQueuedSpinLock(&q);
                continue;
            }
            R->LastDone = j.Fence;
            KeReleaseInStackQueuedSpinLock(&q);
            n.d.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
            n.d.DmaCompleted.SubmissionFenceId = j.Fence;
            Notify(&n);
        }
    }
}

static NTSTATUS APIENTRY RSubmit(const HANDLE Adapter, const DXGKARG_SUBMITCOMMAND *A)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;
    KLOCK_QUEUE_HANDLE q;
    NTSTATUS st = STATUS_SUCCESS;

    KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
    if (R->Head - R->Tail >= QUEUE) {
        R->Bad++;
        st = STATUS_UNSUCCESSFUL;
    } else {
        JOB *j = &R->Job[R->Head % QUEUE];

        j->Fence = A->SubmissionFenceId;
        j->AskedUs = TimeUs();
        j->Owner = A->hContext ? ((const RCONTEXT *)A->hContext)->Number : 0;
        j->Bytes = 0;
        j->Ops = NULL;
        if (A->pDmaBufferPrivateData &&
            A->DmaBufferPrivateDataSubmissionEndOffset > A->DmaBufferPrivateDataSubmissionStartOffset &&
            A->DmaBufferPrivateDataSubmissionEndOffset <= A->DmaBufferPrivateDataSize) {
            j->Ops = (UCHAR *)A->pDmaBufferPrivateData + A->DmaBufferPrivateDataSubmissionStartOffset;
            j->Bytes = A->DmaBufferPrivateDataSubmissionEndOffset - A->DmaBufferPrivateDataSubmissionStartOffset;
        }
        R->LastSubmitted = j->Fence;
        R->Head++;
    }
    KeReleaseInStackQueuedSpinLock(&q);
    (VOID)KeSetEvent(&R->Work, IO_NO_INCREMENT, FALSE);
    return st;
}

static NTSTATUS APIENTRY RPreempt(const HANDLE Adapter, const DXGKARG_PREEMPTCOMMAND *A)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;
    KLOCK_QUEUE_HANDLE q;

    KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
    R->PreemptFence = A->PreemptionFenceId;
    R->PreemptWanted = TRUE;
    KeReleaseInStackQueuedSpinLock(&q);
    (VOID)KeSetEvent(&R->Work, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RCurrentFence(const HANDLE Adapter, DXGKARG_QUERYCURRENTFENCE *A)
{
    A->CurrentFence = ((SCREEN *)Adapter)->Render->LastDone;
    return STATUS_SUCCESS;
}

/* Windows has waited 2 s for a job: forget the queue and count all submitted jobs as over */
static NTSTATUS APIENTRY RReset(const HANDLE Adapter)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;
    KLOCK_QUEUE_HANDLE q;
    LARGE_INTEGER t;

    KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
    R->Halted = TRUE;
    R->Tail = R->Head;
    R->PreemptWanted = FALSE;
    R->LastDone = R->LastSubmitted;
    R->Resets++;
    KeReleaseInStackQueuedSpinLock(&q);
    t.QuadPart = -10 * 10000000LL;
    (VOID)KeWaitForSingleObject(&R->Idle, Executive, KernelMode, FALSE, &t);  /* the job at work must not touch memory any more */
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RRestart(const HANDLE Adapter)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;

    R->Halted = FALSE;
    (VOID)KeSetEvent(&R->Work, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RDebugInfo(const HANDLE Adapter, const DXGKARG_COLLECTDBGINFO *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_SUCCESS;
}

/* ---- the screen ---- */

/* a new picture has come from Windows, whose drawing is done: if it is late, whose time was it? */
static VOID CountLate(RENDER *R)
{
    const ULONGLONG now = TimeUs(), from = R->CameUs, asked = (ULONGLONG)R->DrawAsked, done = (ULONGLONG)R->DrawDone;

    R->CameUs = now;
    if (now - from < 25000 || now - from > 150000 || done < from || done > now || asked > done)
        return;
    R->LateTimes++;
    R->LateUs += now - from;
    R->LateAskUs += asked > from ? asked - from : 0;
    R->LateDrawUs += done - max(asked, from);
}

/* a new picture is on its way to the panel */
static VOID CountShow(RENDER *R)
{
    const ULONGLONG now = TimeUs(), gap = now - R->LastShow;

    R->Shows++;
    if (R->LastShow != 0 && gap < 500000)
        R->Gap[gap < 20000 ? 0 : gap < 37000 ? 1 : gap < 54000 ? 2 : gap < 100000 ? 3 : 4]++;
    R->LastShow = now;
    if (R->BoostCb)
        ExNotifyCallback(R->BoostCb, (PVOID)(ULONG_PTR)T550_BOOST_PICTURE, NULL);
}

/* the primary -> the hidden buffer -> the screen; FALSE = the chip is out of use */
static BOOLEAN ShowByChip(SCREEN *s, LONGLONG Show)
{
    RENDER *R = s->Render;
    LARGE_INTEGER f, t0 = KeQueryPerformanceCounter(&f), t1;
    AD_COPY c;
    BOOLEAN ok, flip = s->Flip.On && FlipWait(&s->Flip);
    const BOOLEAN direct = s->Flip.Direct != 0;

    RtlZeroMemory(&c, sizeof(c));
    c.Src = SHOW_PA(Show);
    c.Dst = flip ? s->Flip.Pa[s->Flip.Front ^ 1] : s->Info.PhysicAddress.LowPart;
    c.SrcPitch = SHOW_PITCH(Show);
    c.DstPitch = s->Info.Pitch;
    c.SrcW = SHOW_COLUMNS(s, Show);
    c.SrcH = SHOW_ROWS(s, Show);
    c.DstW = s->Info.Width;
    c.DstH = s->Info.Height;
    c.DstRect.right = (LONG)c.DstW;
    c.DstRect.bottom = (LONG)c.DstH;
    c.Clip = c.DstRect;
    c.SrcRect.right = (LONG)c.SrcW;
    c.SrcRect.bottom = (LONG)c.SrcH;
    c.Turn = SHOW_TURN(Show);
    LockChip(R);
    ok = AdrenoCan(&c) && AdrenoCopy(&R->Chip, &c, 1);
    UnlockChip(R);
    if (!ok)
        return FALSE;
    if (flip) {
        FlipShow(&s->Flip);
        if (direct)
            (VOID)FlipWait(&s->Flip);   /* Windows' own picture was shown until now: not free before the swap */
    }
    t1 = KeQueryPerformanceCounter(NULL);
    R->ShowUs += (ULONGLONG)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    CountShow(R);
    R->LongestShowUs = max(R->LongestShowUs, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
    return TRUE;
}

/* the same by the processor: slow on the tablet, only for the emulator and after a failure of the chip */
static VOID ShowByCpu(SCREEN *s, const UCHAR *From, LONGLONG Show)
{
    const BOOLEAN direct = s->Flip.Direct != 0;

    if (s->Flip.On && FlipWait(&s->Flip)) {
        ScreenCopy(s, s->Flip.Buf[s->Flip.Front ^ 1], From, SHOW_PITCH(Show), (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)SHOW_TURN(Show));
        FlipShow(&s->Flip);
        if (direct)
            (VOID)FlipWait(&s->Flip);
    } else {
        ScreenCopy(s, s->Fb, From, SHOW_PITCH(Show), (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)SHOW_TURN(Show));
    }
}

/* the numbers of this mode for the report */
static VOID FullReport(RENDER *R, HANDLE k)
{
    RegPut(k, L"FullMB", (ULONG)((R->Size + UPLOAD_BYTES + LISTS_BYTES) >> 20));
    RegPut(k, L"FullEarlyMem", R->Reserved);
    RegPut(k, L"FullJobs", R->Jobs);
    RegPut(k, L"FullOps", R->Ops);
    RegPut(k, L"FullBad", R->Bad);
    RegPut(k, L"FullLost", R->Lost);
    RegPut(k, L"FullVsyncs", R->Vsyncs);
    RegPut(k, L"FullDraws", R->Draws);
    RegPut(k, L"FullNoDraws", R->NoDraws);
    RegPut(k, L"FullRestarts", R->Restarts);
    RegPut(k, L"FullHangValue", R->HangValue);
    RegPut(k, L"GpuLists", R->Chip.Lists);
    {
        UNICODE_STRING     v;
        KLOCK_QUEUE_HANDLE q;
        T550_STAT          stat[T550_STATS];

        RtlInitUnicodeString(&v, L"GpuTrial");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, &R->Trial, sizeof(R->Trial));
        KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
        RtlCopyMemory(stat, R->Stat, sizeof(stat));
        KeReleaseInStackQueuedSpinLock(&q);
        RtlInitUnicodeString(&v, L"GpuDepth");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, &R->DepthTrial, sizeof(R->DepthTrial));
        if (R->Untranslated[0].Magic != 0 || R->Untranslated[1].Magic != 0) {
            RtlInitUnicodeString(&v, L"GpuBadProgram");
            (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, R->Untranslated, sizeof(R->Untranslated));
        }
        if (R->Long[0].Magic != 0) {
            RtlInitUnicodeString(&v, L"GpuLongProgram");
            (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, R->Long, sizeof(R->Long));
        }
        RtlInitUnicodeString(&v, L"GpuFormats");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, &R->FormatTrial, sizeof(R->FormatTrial));
        RtlInitUnicodeString(&v, L"GpuKinds");      /* a torn number in the report does no harm */
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, R->Kind, sizeof(R->Kind));
        RtlInitUnicodeString(&v, L"GpuSlow");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, &R->Slow, sizeof(R->Slow));
        RtlInitUnicodeString(&v, L"GpuPrograms");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, stat, sizeof(stat));
    }
    RegPut(k, L"FullFlips", R->Flips);
    RegPut(k, L"FullPreempts", R->Preempts);
    RegPut(k, L"FullResets", R->Resets);
    RegPut(k, L"GpuOn", R->Chip.On != 0);
    RegPut(k, L"GpuWhy", R->Chip.Why);
    RegPut(k, L"GpuWhyValue", R->Chip.WhyValue);
    RegPut(k, L"GpuVersion", R->Chip.Version);
    RegPut(k, L"GpuOps", R->ChipOps);
    RegPut(k, L"CanBlank", R->CanBlank);
    RegPut(k, L"Blanks", R->Blanks);
    RegPut(k, L"BlankKB", R->BlankKB);
    RegPut(k, L"CpuOps", R->CpuOps);
    RegPut(k, L"GpuBatches", R->Chip.Batches);
    RegPut(k, L"GpuMs", (ULONG)(R->Chip.SumUs / 1000));
    RegPut(k, L"GpuLongestUs", R->Chip.LongestUs);
    RegPut(k, L"GpuIrqs", R->Chip.Irqs);
    RegPut(k, L"GpuIrqErrors", R->Chip.IrqErrors);
    RegPut(k, L"GpuShows", R->Shows);
    RegPut(k, L"GpuShowMs", (ULONG)(R->ShowUs / 1000));
    RegPut(k, L"JobMs", (ULONG)(R->JobUs / 1000));
    RegPut(k, L"JobLongestUs", R->LongestJobUs);
    RegPut(k, L"CpuMs", (ULONG)(R->CpuUs / 1000));
    RegPut(k, L"CpuFills", R->CpuFills);
    RegPut(k, L"CpuCopies", R->CpuCopies);
    RegPut(k, L"CpuKB", R->CpuKB);
    RegPut(k, L"Gap20", R->Gap[0]);
    RegPut(k, L"Gap37", R->Gap[1]);
    RegPut(k, L"Gap54", R->Gap[2]);
    RegPut(k, L"Gap100", R->Gap[3]);
    RegPut(k, L"Gap500", R->Gap[4]);
    RegPut(k, L"LateTimes", R->LateTimes);
    RegPut(k, L"LateMs", (ULONG)(R->LateUs / 1000));
    RegPut(k, L"LateAskMs", (ULONG)(R->LateAskUs / 1000));
    RegPut(k, L"LateDrawMs", (ULONG)(R->LateDrawUs / 1000));
    RegPut(k, L"HasTiles", R->HasTiles);
    RegPut(k, L"HasDepth", R->HasDepth);
    RegPut(k, L"TileRuns", R->TileRuns);
    RegPut(k, L"TileBlend", R->TileBlend);
    RegPut(k, L"TileHangs", R->TileHangs);
    RegPut(k, L"TileSavedMs", (ULONG)(max(R->TileSavedUs, 0) / 1000));
    RegPut(k, L"TileKinds", R->Kinds);
    RegPut(k, L"CostOpaque", R->Cost.Opaque);
    RegPut(k, L"CostBlend", R->Cost.Blend);
    RegPut(k, L"CostLayer", R->Cost.Layer);
    RegPut(k, L"CostTile", R->Cost.Tile);
    RegPut(k, L"CostJob", R->Cost.Job);
    RegPut(k, L"CostLoad", R->Cost.Load);
    RegPut(k, L"Unloaded", R->Unloaded);
    RegPut(k, L"CostTimes", R->Cost.Measured);
    RegPut(k, L"TileJobs", R->TileJobs);
    RegPut(k, L"Tiles", R->Tiles);
    RegPut(k, L"TileMs", (ULONG)(R->TileUs / 1000));
    RegPut(k, L"TileLongestUs", R->LongestTileUs);
    RegPut(k, L"Directs", R->Directs);
    RegPut(k, L"GpuMHz", R->Chip.On ? (R->Chip.Fast ? 400 : 266) : 0);
    RegPut(k, L"FastTimes", R->FastTimes);
    RegPut(k, L"FastBad", R->FastBad);
    RegPut(k, L"FastWhy", R->FastWhy);
    RegPut(k, L"GpuDegC", (ULONG)max(R->DegC, 0));
    RegPut(k, L"MPixels", (ULONG)(R->KPixels >> 10));
    RegPut(k, L"PsWork", (ULONG)(R->PsWork >> 10));
    RegPut(k, L"BeatsLate", R->Late);
    RegPut(k, L"FlipTimes", R->FlipTimes);
    RegPut(k, L"FlipMs", (ULONG)(R->FlipUs / 1000));
    RegPut(k, L"Job4", R->JobTime[0]);
    RegPut(k, L"Job8", R->JobTime[1]);
    RegPut(k, L"Job12", R->JobTime[2]);
    RegPut(k, L"Job17", R->JobTime[3]);
    RegPut(k, L"JobMore", R->JobTime[4]);
    RegPut(k, L"GpuLongestShowUs", R->LongestShowUs);
    RegPut(k, L"FullPagedKB", (ULONG)(R->PagedBytes >> 10));
    TracePut(k);
    if (R->Bad != 0) {
        UNICODE_STRING v;

        RtlInitUnicodeString(&v, L"FullFirstBad");
        (VOID)ZwSetValueKey(k, &v, 0, REG_BINARY, &R->FirstBad, sizeof(R->FirstBad));
    }
}

/*
 * The same on the SD card: after a start with a black picture the report is only made in the next start of Windows.
 * Not often, and written out at once.
 */
static VOID SaveLast(SCREEN *s, NTSTATUS Status, ULONG Seconds)
{
    HANDLE k = RegOpen(REG_BASE L"\\" T550_DISP_LAST, REG_OPTION_NON_VOLATILE);

    if (!k)
        return;
    RegPut(k, L"Boot", SharedUserData->BootId);
    RegPut(k, L"Seconds", Seconds);
    RegPut(k, L"Status", (ULONG)Status);
    RegPut(k, L"Active", s->Active);
    RegPut(k, L"Visible", s->Visible);
    RegPut(k, L"Rotation", (ULONG)s->Rotation);
    RegPut(k, L"FlipOn", s->Flip.On);
    RegPut(k, L"FlipWhy", s->Flip.Why);
    RegPut(k, L"Flips", s->Flip.Flips);
    RegPut(k, L"LeadUs", s->Flip.LeadUs);
    RegPut(k, L"LeadSpread", s->Flip.LeadSpread);
    if (s->Render) {
        RegPut(k, L"LeadFixed", s->Render->LeadFixed);
        FullReport(s->Render, k);
    }
    (VOID)ZwFlushKey(k);
    ZwClose(k);
}

/* t550plat stops: its voltage goes away. It waits for this, and it is never called with the chip's lock held */
static VOID SlowDown(PVOID Context)
{
    RENDER *R = Context;

    LARGE_INTEGER t;
    ULONG i;

    t.QuadPart = -10000;
    LockChip(R);
    R->MayFast = FALSE;
    for (i = 0; !AdrenoFast(&R->Chip, FALSE) && R->Chip.On; i++) {
        if (i == 20) {
            AdrenoStop(&R->Chip);       /* never fast without the voltage; the processor goes on */
            break;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
    UnlockChip(R);
}

/* 400 MHz as long as t550plat provides the voltage and nothing is too hot; FALSE = the callback has nobody behind it */
static BOOLEAN AskSpeed(RENDER *R, ULONG Want)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(T550_GPU_SPEED_CALLBACK);
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT cb;
    T550_GPU_SPEED m;

    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&cb, &oa, FALSE, TRUE)))
        return FALSE;
    RtlZeroMemory(&m, sizeof(m));
    m.Size = sizeof(m);
    m.Want = Want;
    m.Drop = SlowDown;
    m.Context = R;
    ExNotifyCallback(cb, &m, NULL);
    ObDereferenceObject(cb);
    if (Want)
        R->DegC = m.DegC;
    return m.Ok != 0;
}

static VOID SpeedTick(RENDER *R)
{
    BOOLEAN ok;

    if (!R->HasChip)
        return;
    LockChip(R);
    R->MayFast = TRUE;
    UnlockChip(R);
    if (!R->NoFast && !R->FastBad && R->Chip.On && AskSpeed(R, 1)) {
        LockChip(R);
        ok = !R->Chip.On || R->Chip.Fast || !R->MayFast;    /* taken back meanwhile: asked again next time */
        if (!ok) {
            ok = AdrenoFast(&R->Chip, TRUE);
            R->FastWhy = R->Chip.FastWhy;
            if (ok) {
                R->FastTimes++;
                (VOID)InterlockedExchange(&R->BenchWanted, 1);
            }
            else if (R->FastWhy != AD_FAST_BUSY) {
                R->FastBad = TRUE;
            }
            if (!R->Chip.On && R->Chip.Why == AD_HANG)
                Restart(R);
        }
        UnlockChip(R);
        if (ok)
            return;
    }
    SlowDown(R);
    (VOID)AskSpeed(R, 0);
}

/* every 5 seconds the numbers for the app; a thread of its own, because the SD card can be slow */
static VOID Saver(PVOID Context)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;
    LARGE_INTEGER t;
    ULONG five = 0;
    HANDLE k;

    t.QuadPart = -5 * 10000000LL;
    while (KeWaitForSingleObject(&R->Quit, Executive, KernelMode, FALSE, &t) == STATUS_TIMEOUT) {
        five++;
        SpeedTick(R);
        LiveReport(s, STATUS_SUCCESS);
        k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
        if (k) {
            FullReport(R, k);
            RegPut(k, L"LeadUs", s->Flip.LeadUs);
            RegPut(k, L"LeadSpread", s->Flip.LeadSpread);
            RegPut(k, L"LeadFixed", R->LeadFixed);
            ZwClose(k);
        }
        if (s->Armed && s->Visible && KeQueryInterruptTime() - s->StartTime > 60 * 10000000ULL)
            GuardGood(s);
        if (five == 1 || five == 3 || five == 6 || five == 12 || five == 24 || five == 48 || five % 360 == 0)
            SaveLast(s, STATUS_SUCCESS, five * 5);
    }
    if (R->HasChip) {
        SlowDown(R);
        (VOID)AskSpeed(R, 0);
    }
    SaveLast(s, STATUS_SUCCESS, five * 5);
    k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
    if (k) {
        RegPut(k, L"FullOn", 0);
        ZwClose(k);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* the new picture, if there is one, goes to the panel; with the screen's lock */
static VOID ShowNew(SCREEN *s)
{
    RENDER  *R = s->Render;
    LONGLONG Show;
    UCHAR   *from;

    /* the emulator's small checks also catch what Windows writes without a job: always there */
    if (!InterlockedExchange(&R->Dirty, 0) && R->HasChip)
        return;
    Show = R->Primary;                  /* after the mark: whoever sets it has written the address before */
    if (Show == 0)
        return;
    from = Seg(R, SHOW_PA(Show), (ULONGLONG)SHOW_PITCH(Show) * SHOW_ROWS(s, Show));
    if (!from) {
        R->LastCopied = SHOW_PA(Show);
        return;
    }
    if ((Show & SHOW_DIRECT) && s->Flip.On) {
        /* a newer one that has come meanwhile is already in place or sets Dirty after this and is next */
        if (s->Flip.Direct == 0)
            FlipDirect(&s->Flip, SHOW_PA(Show));
        else if (R->Primary == Show)
            (VOID)FlipQuick(&s->Flip, SHOW_PA(Show));
        return;
    }
    if (!R->Chip.On || !ShowByChip(s, Show))
        ShowByCpu(s, from, Show);
    R->LastCopied = SHOW_PA(Show);
}

/*
 * Once per refresh of the panel: the shown picture goes there, then Windows gets its beat. The display unit counts its
 * refreshes; without that (emulator, screen off) a timer gives 60 beats a second.
 */
/* sleeps until When; FALSE = the driver stops */
static BOOLEAN SleepUntil(RENDER *R, PEX_TIMER Timer, ULONGLONG When)
{
    const ULONGLONG now = TimeUs();
    LARGE_INTEGER   t;
    PVOID           w[2];

    w[0] = &R->Quit;
    w[1] = Timer;
    t.QuadPart = When > now + 100 ? -(LONGLONG)(When - now) * 10 : -1000;
    if (Timer)
        (VOID)ExSetTimer(Timer, t.QuadPart, 0, NULL);
    return KeWaitForMultipleObjects(Timer ? 2 : 1, w, WaitAny, Executive, KernelMode, FALSE, Timer ? NULL : &t, NULL) != STATUS_WAIT_0;
}

/*
 * The counter tells when a refresh begins, the display unit takes the next picture over LeadUs before that. Windows hears
 * of it right after the taking over: a picture then has the whole time until the next one, and the fingers' places
 * (t550touch) come at the same moment, so that a dragged window has the whole time, too.
 */
static VOID Beat(PVOID Context)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;
    PEX_TIMER timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);
    ULONGLONG next = TimeUs() + VSYNC_100NS / 10, edge = 0;
    ULONG     frame = 0, period = 0;    /* period: 1/16 us */
    BOOLEAN   counting = FALSE;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 1);
    for (;;) {
        LARGE_INTEGER t;
        ULONGLONG now;
        ULONG shown;
        BOOLEAN direct, told = FALSE;
        NOTE n;

        if (!SleepUntil(R, timer, next))
            break;
        LockScreen(s);
        now = TimeUs();
        if (s->Flip.On && s->Flip.Counts) {
            const ULONG f = FlipFrame(&s->Flip), gone = f - frame;

            if (counting && gone == 0 && now < next + 40000) {      /* too early; a counter that stands still is no reason to stop */
                UnlockScreen(s);
                if (timer) {
                    (VOID)ExSetTimer(timer, -3000, 0, NULL);
                    (VOID)KeWaitForSingleObject(timer, Executive, KernelMode, FALSE, NULL);
                } else {
                    t.QuadPart = -3000;
                    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &t);
                }
                LockScreen(s);
                now = TimeUs();
                if (s->Flip.On && s->Flip.Counts && FlipFrame(&s->Flip) == frame && now < next + 40000) {
                    UnlockScreen(s);
                    continue;           /* next is over: only a short sleep */
                }
            } else if (counting && gone > 1 && gone < 1000) {
                R->Late += gone - 1;
            }
            if (period == 0)
                period = s->Flip.RefreshUs * 16;
            if (counting && gone == 1 && now - edge > 16000 && now - edge < 17500)      /* the panel's own pace, exactly */
                period = (ULONG)((LONG)period + ((LONG)((now - edge) * 16) - (LONG)period) / 16);
            edge = now;
            frame = s->Flip.On ? FlipFrame(&s->Flip) : 0;
            counting = s->Flip.On;
            next = now + period / 16 - EARLY_US;
            if (s->Flip.LeadUs > EARLY_US + 100) {
                UnlockScreen(s);
                if (!SleepUntil(R, timer, edge + period / 16 - s->Flip.LeadUs + TELL_US))
                    break;
                LockScreen(s);
                now = TimeUs();
                told = TRUE;
            }
        } else {
            counting = FALSE;
            next = next + VSYNC_100NS / 10 > now ? next + VSYNC_100NS / 10 : now + VSYNC_100NS / 10;
        }
        direct = s->Flip.Direct != 0;
        shown = FlipTaken(&s->Flip);
        if (direct && s->Flip.Direct == 0)
            (VOID)InterlockedExchange(&R->Dirty, 1);    /* given up: the picture has to be copied */
        /* one that was written in the middle between two beats says whether the moment is right; every picture once */
        if (told && direct && s->Flip.Direct != 0 && R->AskedUs != R->JudgedUs && now - (ULONGLONG)R->AskedUs > 1500 && now - (ULONGLONG)R->AskedUs < 13000) {
            R->JudgedUs = R->AskedUs;
            if (shown == s->Flip.Direct) {
                R->TellEarly = 0;
            } else if (++R->TellEarly >= 6) {   /* written long ago and still not taken over: that happens later than measured */
                s->Flip.LeadUs -= min(s->Flip.LeadUs, 250u);
                R->LeadFixed++;
                R->TellEarly = 0;
            }
        }
        if (shown != 0 && shown != R->LastTaken) {
            R->Directs++;
            CountShow(R);
        }
        R->LastTaken = shown;
        if (s->Active && s->Fb && s->Visible)
            ShowNew(s);
        else
            R->LastCopied = SHOW_PA(R->Primary);        /* nothing is shown: Windows must not wait for it */
        /* a direct picture counts from the refresh on that has taken it, a copied one at once */
        if (s->Flip.Direct == 0 || shown == 0)
            shown = R->LastCopied;
        UnlockScreen(s);
        (VOID)InterlockedExchange64(&R->BeatUs, (LONGLONG)TimeUs());
        if (R->VsyncOn) {
            RtlZeroMemory(&n, sizeof(n));
            n.s = s;
            n.d.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            n.d.CrtcVsync.PhysicalAddress.QuadPart = shown;
            Notify(&n);
            R->Vsyncs++;
        }
        if (R->BeatCb && s->Visible)
            ExNotifyCallback(R->BeatCb, (PVOID)(ULONG_PTR)R->BeatUs, NULL);
    }
    if (timer)
        (VOID)ExDeleteTimer(timer, TRUE, TRUE, NULL);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* can come at the interrupt's level: only take the address over */
static NTSTATUS APIENTRY RSetAddress(const HANDLE Adapter, const DXGKARG_SETVIDPNSOURCEADDRESS *A)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;

    if (A->VidPnSourceId != 0)
        return STATUS_INVALID_PARAMETER;
    {
        /* the numbers of a program's own picture: only if they fit to the panel and into the memory */
        const SCREEN     *s = Adapter;
        const ALLOC_INFO *i = A->hAllocation ? &((const ALLOC *)A->hAllocation)->Info : NULL;
        ULONG             pitch = s->Info.Pitch, turn = D3DKMDT_VPPR_IDENTITY;
        LONGLONG          direct = 0;

        if (i && i->Rotation >= D3DKMDT_VPPR_IDENTITY && i->Rotation <= D3DKMDT_VPPR_ROTATE270) {
            const BOOLEAN side = i->Rotation == D3DKMDT_VPPR_ROTATE90 || i->Rotation == D3DKMDT_VPPR_ROTATE270;
            const ULONG   w = side ? s->Info.Height : s->Info.Width, h = side ? s->Info.Width : s->Info.Height;

            if (i->Width != w || i->Height != h || i->Pitch < w * 4 || i->Pitch > 0x20000 || (i->Pitch & 127) != 0 || (ULONGLONG)i->Pitch * h > i->Bytes)
                return STATUS_INVALID_PARAMETER;
            pitch = i->Pitch;
            turn = i->Rotation;
            /* Rotation is only set in pictures that Windows swaps: nothing is drawn into them while they are shown */
            if (turn == D3DKMDT_VPPR_IDENTITY && pitch == s->Info.Pitch && !R->NoDirect &&
                Seg(R, (ULONGLONG)A->PrimaryAddress.QuadPart, (ULONGLONG)pitch * h))
                direct = SHOW_DIRECT;
        }
        (VOID)InterlockedExchange64(&R->Primary, SHOW(A->PrimaryAddress.QuadPart, pitch, turn) | direct);
        /* at once, so that it is on the panel with the next refresh; else the beat does it */
        if (direct && FlipQuick(&((SCREEN *)Adapter)->Flip, (ULONG)A->PrimaryAddress.QuadPart)) {
            const ULONGLONG at = TimeUs(), us = at - (ULONGLONG)R->BeatUs;

            (VOID)InterlockedExchange64(&R->AskedUs, (LONGLONG)at);
            if (us < 100000) {
                R->FlipUs += us;
                R->FlipTimes++;
            }
        }
    }
    (VOID)InterlockedExchange(&R->Dirty, 1);
    R->Flips++;
    CountLate(R);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RControlInterrupt(const HANDLE Adapter, const DXGK_INTERRUPT_TYPE Type, BOOLEAN Enable)
{
    if (Type != DXGK_INTERRUPT_CRTC_VSYNC)
        return STATUS_NOT_IMPLEMENTED;
    ((SCREEN *)Adapter)->Render->VsyncOn = Enable;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RScanLine(const HANDLE Adapter, DXGKARG_GETSCANLINE *A)
{
    UNREFERENCED_PARAMETER(Adapter);
    A->InVerticalBlank = FALSE;
    A->ScanLine = 0;
    return STATUS_SUCCESS;
}

/* ---- memory ---- */

static NTSTATUS APIENTRY RQueryAdapterInfo(const HANDLE Adapter, const DXGKARG_QUERYADAPTERINFO *Q)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;

    switch (Q->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *c = Q->pOutputData;

        if (Q->OutputDataSize < sizeof(*c))
            return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(c, sizeof(*c));
        c->WDDMVersion = DXGKDDI_WDDMv1_2;
        c->HighestAcceptableAddress.QuadPart = 0xFFFFFFFF;      /* the chip knows 32 address bits */
        c->MaxAllocationListSlotId = 0xFFFF;
        c->MaxQueuedFlipOnVSync = 1;
        c->FlipCaps.FlipOnVSyncMmIo = 1;
        c->PresentationCaps.NoScreenToScreenBlt = 1;    /* a copy never reads the picture it writes */
        c->PresentationCaps.NoOverlapScreenBlt = 1;
        c->SchedulingCaps.MultiEngineAware = 1;
        c->SchedulingCaps.PreemptionAware = 1;
        c->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        c->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->SupportNonVGA = TRUE;
        c->SupportSmoothRotation = TRUE;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_UMDRIVERPRIVATE: { /* t550um.dll asks */
        T550_OFFER *o = Q->pOutputData;
        HANDLE      k;

        if (Q->OutputDataSize < (UINT)FIELD_OFFSET(T550_OFFER, Plain))
            return STATUS_BUFFER_TOO_SMALL;
        k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);
        o->Magic = T550_OFFER_MAGIC;
        if (Q->OutputDataSize >= sizeof(*o))
            o->Plain = RegGet(k, L"NoQuick") != 0;
        o->Level = RegGet(k, L"Level91") != 0 || (R->HasChip && (R->FormatTrial.Hang != 0 || R->FormatTrial.Done == 0)) ? 0x9100 : 0x9300;
        if (k)
            ZwClose(k);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_QUERYSEGMENT3: {
        DXGK_QUERYSEGMENTOUT3 *o = Q->pOutputData;
        DXGK_SEGMENTDESCRIPTOR3 *d;

        if (Q->OutputDataSize < sizeof(*o))
            return STATUS_BUFFER_TOO_SMALL;
        o->NbSegment = 1;
        o->PagingBufferSegmentId = 0;
        o->PagingBufferSize = DMA_BYTES;
        o->PagingBufferPrivateDataSize = PRIV_BYTES;
        d = o->pSegmentDescriptor;
        if (d) {                        /* the first question is only about the number */
            RtlZeroMemory(d, sizeof(*d));
            d->Flags.CpuVisible = 1;
            d->BaseAddress = R->Pa;
            d->CpuTranslatedAddress = R->Pa;
            d->Size = R->Size;
            d->CommitLimit = R->Size;
        }
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static ULONG PitchOf(ULONG Width)
{
    return (Width * 4 + 127) & ~127u;       /* 32 pixels: what the chip needs for pictures it draws to */
}

static NTSTATUS APIENTRY RStandardAllocation(const HANDLE Adapter, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *A)
{
    SCREEN *s = Adapter;
    ALLOC_INFO i;

    RtlZeroMemory(&i, sizeof(i));
    i.Magic = T550_ALLOC_MAGIC;
    i.Kind = (ULONG)A->StandardAllocationType;
    switch (A->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        i.Width = A->pCreateSharedPrimarySurfaceData->Width;
        i.Height = A->pCreateSharedPrimarySurfaceData->Height;
        i.Format = (ULONG)A->pCreateSharedPrimarySurfaceData->Format;
        i.Pitch = s->Info.Pitch;            /* the display unit's own pitch: it shows this memory directly */
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        i.Width = A->pCreateShadowSurfaceData->Width;
        i.Height = A->pCreateShadowSurfaceData->Height;
        i.Format = (ULONG)A->pCreateShadowSurfaceData->Format;
        i.Pitch = A->pCreateShadowSurfaceData->Pitch = PitchOf(i.Width);
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        i.Width = A->pCreateStagingSurfaceData->Width;
        i.Height = A->pCreateStagingSurfaceData->Height;
        i.Format = (ULONG)D3DDDIFMT_X8R8G8B8;
        i.Pitch = A->pCreateStagingSurfaceData->Pitch = PitchOf(i.Width);
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        i.Width = A->pCreateGdiSurfaceData->Width;
        i.Height = A->pCreateGdiSurfaceData->Height;
        i.Format = (ULONG)A->pCreateGdiSurfaceData->Format;
        i.Pitch = A->pCreateGdiSurfaceData->Pitch = PitchOf(i.Width);
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    if (i.Width == 0 || i.Height == 0 || i.Width > 8192 || i.Height > 8192 || i.Pitch < i.Width * 4)
        return STATUS_INVALID_PARAMETER;
    i.Bytes = ROUND_TO_PAGES((ULONGLONG)i.Pitch * i.Height);
    /* first question: how much private data */
    if (A->pAllocationPrivateDriverData) {
        if (A->AllocationPrivateDriverDataSize < sizeof(i))
            return STATUS_BUFFER_TOO_SMALL;
        RtlCopyMemory(A->pAllocationPrivateDriverData, &i, sizeof(i));
    }
    A->AllocationPrivateDriverDataSize = sizeof(i);
    A->ResourcePrivateDriverDataSize = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RDestroyAllocation(const HANDLE Adapter, const DXGKARG_DESTROYALLOCATION *A)
{
    ULONG i;

    UNREFERENCED_PARAMETER(Adapter);
    for (i = 0; i < A->NumAllocations; i++) {
        if (A->pAllocationList[i])
            ExFreePoolWithTag(A->pAllocationList[i], R_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RCreateAllocation(const HANDLE Adapter, DXGKARG_CREATEALLOCATION *A)
{
    SCREEN *s = Adapter;
    ULONG i;

    for (i = 0; i < A->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *a = &A->pAllocationInfo[i];
        ALLOC_INFO in = {0};
        ALLOC *p = NULL;

        if (a->pPrivateDriverData && a->PrivateDriverDataSize >= sizeof(in)) {
            RtlCopyMemory(&in, a->pPrivateDriverData, sizeof(in));
            if (in.Magic == T550_ALLOC_MAGIC && in.Bytes != 0 && in.Bytes <= s->Render->Size) {
#pragma warning(suppress: 4996)
                p = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*p), R_TAG);
            }
        }
        if (!p) {                       /* undo what this call has made so far */
            while (i > 0) {
                ExFreePoolWithTag(A->pAllocationInfo[--i].hAllocation, R_TAG);
                A->pAllocationInfo[i].hAllocation = NULL;
            }
            return STATUS_INVALID_PARAMETER;
        }
        p->Info = in;
        a->Alignment = PAGE_SIZE;
        a->Size = (SIZE_T)in.Bytes;
        a->PitchAlignedSize = 0;
        a->HintedBank.Value = 0;
        a->PreferredSegment.Value = 0;
        a->PreferredSegment.SegmentId0 = SEGMENT_ID;
        a->SupportedReadSegmentSet = 1u << (SEGMENT_ID - 1);
        a->SupportedWriteSegmentSet = 1u << (SEGMENT_ID - 1);
        a->EvictionSegmentSet = 0;
        a->MaximumRenamingListLength = 0;
        a->Flags.Value = 0;
        a->Flags.CpuVisible = in.Shared == 0;
        a->pAllocationUsageHint = NULL;
        a->AllocationPriority = in.Kind == D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE
                                    ? D3DDDI_ALLOCATIONPRIORITY_MAXIMUM : D3DDDI_ALLOCATIONPRIORITY_NORMAL;
        a->hAllocation = p;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RDescribeAllocation(const HANDLE Adapter, DXGKARG_DESCRIBEALLOCATION *A)
{
    const ALLOC *p = A->hAllocation;
    const BOOLEAN side = p->Info.Rotation == D3DDDI_ROTATION_90 || p->Info.Rotation == D3DDDI_ROTATION_270;

    UNREFERENCED_PARAMETER(Adapter);
    /* Windows compares the size with the panel's mode, which is not turned */
    A->Width = side ? p->Info.Height : p->Info.Width;
    A->Height = side ? p->Info.Width : p->Info.Height;
    A->Format = (D3DDDIFORMAT)p->Info.Format;
    A->MultisampleMethod.NumSamples = 0;
    A->MultisampleMethod.NumQualityLevels = 0;
    A->RefreshRate.Numerator = 60;
    A->RefreshRate.Denominator = 1;
    A->PrivateDriverFormatAttribute = 0;
    A->Rotation = p->Info.Rotation >= D3DDDI_ROTATION_IDENTITY && p->Info.Rotation <= D3DDDI_ROTATION_270 ? (D3DDDI_ROTATION)p->Info.Rotation : D3DDDI_ROTATION_IDENTITY;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RCloseAllocation(const HANDLE Device, const DXGKARG_CLOSEALLOCATION *A)
{
    ULONG i;

    UNREFERENCED_PARAMETER(Device);
    for (i = 0; i < A->NumAllocations; i++) {
        if (A->pOpenHandleList[i])
            ExFreePoolWithTag(A->pOpenHandleList[i], R_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY ROpenAllocation(const HANDLE Device, const DXGKARG_OPENALLOCATION *A)
{
    SCREEN *s = ((RDEVICE *)Device)->Screen;
    ULONG i;

    for (i = 0; i < A->NumAllocations; i++) {
        DXGKARGCB_GETHANDLEDATA g;
        OPENED *o;

        RtlZeroMemory(&g, sizeof(g));
        g.hObject = A->pOpenAllocation[i].hAllocation;
        g.Type = DXGK_HANDLE_ALLOCATION;
#pragma warning(suppress: 4996)
        o = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*o), R_TAG);
        if (o)
            o->Alloc = s->Dxgk.DxgkCbGetHandleData(&g);
        if (!o || !o->Alloc) {
            if (o)
                ExFreePoolWithTag(o, R_TAG);
            while (i > 0) {
                ExFreePoolWithTag(A->pOpenAllocation[--i].hDeviceSpecificAllocation, R_TAG);
                A->pOpenAllocation[i].hDeviceSpecificAllocation = NULL;
            }
            return STATUS_INVALID_PARAMETER;
        }
        A->pOpenAllocation[i].hDeviceSpecificAllocation = o;
    }
    return STATUS_SUCCESS;
}

/* ---- devices and contexts ---- */

static NTSTATUS APIENTRY RCreateDevice(const HANDLE Adapter, DXGKARG_CREATEDEVICE *A)
{
#pragma warning(suppress: 4996)
    RDEVICE *d = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*d), R_TAG);

    if (!d)
        return STATUS_NO_MEMORY;
    d->Screen = Adapter;
    d->Handle = A->hDevice;
    A->hDevice = d;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RDestroyDevice(const HANDLE Device)
{
    ExFreePoolWithTag(Device, R_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RCreateContext(const HANDLE Device, DXGKARG_CREATECONTEXT *A)
{
    RCONTEXT *c;

    if (A->NodeOrdinal != 0)
        return STATUS_INVALID_PARAMETER;
#pragma warning(suppress: 4996)
    c = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*c), R_TAG);
    if (!c)
        return STATUS_NO_MEMORY;
    c->Device = Device;
    c->Number = (ULONG)InterlockedIncrement(&g_Contexts);
    if (c->Number == 0)
        c->Number = (ULONG)InterlockedIncrement(&g_Contexts);
    A->hContext = c;
    RtlZeroMemory(&A->ContextInfo, sizeof(A->ContextInfo));
    A->ContextInfo.DmaBufferSize = DMA_BYTES;
    A->ContextInfo.DmaBufferSegmentSet = 0;         /* contiguous ordinary memory */
    A->ContextInfo.DmaBufferPrivateDataSize = PRIV_BYTES;
    A->ContextInfo.AllocationListSize = LIST_MAX;
    A->ContextInfo.PatchLocationListSize = LIST_MAX;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RDestroyContext(const HANDLE Context)
{
    ExFreePoolWithTag(Context, R_TAG);
    return STATUS_SUCCESS;
}

/* ---- building jobs ---- */

static ULONG PageOpBytes(ULONG Pages)
{
    return max((ULONG)sizeof(OP), (ULONG)((FIELD_OFFSET(OP, Page.Pfn) + Pages * sizeof(PFN_NUMBER) + 7) & ~7u));
}

static NTSTATUS APIENTRY RPaging(const HANDLE Adapter, DXGKARG_BUILDPAGINGBUFFER *A)
{
    UCHAR *priv = A->pDmaBufferPrivateData;
    ULONG left = A->DmaBufferPrivateDataSize;
    BOOLEAN any = FALSE;
    OP *o;

    UNREFERENCED_PARAMETER(Adapter);
    switch (A->Operation) {
    case DXGK_OPERATION_FILL:
        if (left < sizeof(OP) || A->DmaSize < DMA_USED)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        o = (OP *)priv;
        RtlZeroMemory(o, sizeof(*o));
        o->Kind = OP_SET;
        o->Size = sizeof(OP);
        o->Dst = (ULONGLONG)A->Fill.Destination.SegmentAddress.QuadPart;
        o->Page.Bytes = A->Fill.FillSize;
        o->Page.Pattern = A->Fill.FillPattern;
        priv += sizeof(OP);
        any = TRUE;
        break;
    case DXGK_OPERATION_TRANSFER: {
        const BOOLEAN in = A->Transfer.Source.SegmentId == 0, out = A->Transfer.Destination.SegmentId == 0;
        ULONGLONG at = (ULONGLONG)A->MultipassOffset * PAGE_SIZE;

        if (in && out)
            return STATUS_INVALID_PARAMETER;
        while (at < A->Transfer.TransferSize) {
            ULONGLONG n = A->Transfer.TransferSize - at;
            ULONG pages = 0, bytes;

            if (in || out) {
                n = min(n, CHUNK);
                pages = (ULONG)((n + PAGE_SIZE - 1) / PAGE_SIZE);
            }
            bytes = PageOpBytes(pages);
            if (left < bytes || A->DmaSize < DMA_USED) {
                A->MultipassOffset = (UINT)(at / PAGE_SIZE);
                A->pDmaBufferPrivateData = priv;
                if (any)
                    A->pDmaBuffer = (UCHAR *)A->pDmaBuffer + DMA_USED;
                return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            }
            o = (OP *)priv;
            RtlZeroMemory(o, bytes);
            o->Kind = in ? OP_PAGEIN : out ? OP_PAGEOUT : OP_MOVE;
            o->Size = bytes;
            o->Page.Bytes = n;
            o->Page.Pages = pages;
            if (!in)
                o->Src = (ULONGLONG)A->Transfer.Source.SegmentAddress.QuadPart + A->Transfer.TransferOffset + at;
            if (!out)
                o->Dst = (ULONGLONG)A->Transfer.Destination.SegmentAddress.QuadPart + A->Transfer.TransferOffset + at;
            if (pages != 0) {
                const MDL *m = in ? A->Transfer.Source.pMdl : A->Transfer.Destination.pMdl;

                RtlCopyMemory(o->Page.Pfn, (const PFN_NUMBER *)(m + 1) + A->Transfer.MdlOffset + at / PAGE_SIZE,
                              pages * sizeof(PFN_NUMBER));
            }
            priv += bytes;
            left -= bytes;
            at += n;
            any = TRUE;
        }
        A->MultipassOffset = 0;
        break;
    }
    case DXGK_OPERATION_DISCARD_CONTENT:
    case DXGK_OPERATION_READ_PHYSICAL:
    case DXGK_OPERATION_WRITE_PHYSICAL:
        break;                          /* nothing to do for this chip */
    default:
        return STATUS_NOT_SUPPORTED;
    }
    if (any) {
        A->pDmaBufferPrivateData = priv;
        A->pDmaBuffer = (UCHAR *)A->pDmaBuffer + DMA_USED;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN Cut(RECT *r, const RECT *by)
{
    r->left = max(r->left, by->left);
    r->top = max(r->top, by->top);
    r->right = min(r->right, by->right);
    r->bottom = min(r->bottom, by->bottom);
    return r->left < r->right && r->top < r->bottom;
}

/* from the turned desktop's coordinates to the panel's, as CopyRect32 in disp.c does it; W x H = the panel */
static VOID Turn(RECT *r, D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation, LONG W, LONG H)
{
    const RECT d = *r;

    switch (Rotation) {
    case D3DKMDT_VPPR_ROTATE90:
        r->left = d.top;        r->right = d.bottom;
        r->top = H - d.right;   r->bottom = H - d.left;
        break;
    case D3DKMDT_VPPR_ROTATE180:
        r->left = W - d.right;  r->right = W - d.left;
        r->top = H - d.bottom;  r->bottom = H - d.top;
        break;
    case D3DKMDT_VPPR_ROTATE270:
        r->left = W - d.bottom; r->right = W - d.top;
        r->top = d.left;        r->bottom = d.right;
        break;
    default:
        break;
    }
}

/* the screen's own picture memory */
static BOOLEAN IsPrimary(const OPENED *o)
{
    return o->Alloc->Info.Kind == T550_ALLOC_PRIMARY && o->Alloc->Info.Rotation == 0;
}

static NTSTATUS APIENTRY RPresent(const HANDLE Context, DXGKARG_PRESENT *A)
{
    SCREEN *s = ((RCONTEXT *)Context)->Device->Screen;
    const OPENED *so = A->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
    const OPENED *to = A->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
    UCHAR *priv = A->pDmaBufferPrivateData;
    ULONG left = A->DmaBufferPrivateDataSize, i;
    /* what the panel shows is stored turned; every other picture is upright */
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = A->Flags.Rotate ? s->Rotation : D3DKMDT_VPPR_IDENTITY, turn = rot, op = rot;
    RECT whole, dst, src;
    LONG w, h;

    if (A->Flags.Flip)
        return STATUS_SUCCESS;          /* done by RSetAddress */
    if (!to || (!so && !A->Flags.ColorFill))
        return STATUS_INVALID_PARAMETER;
    if (!A->Flags.Blt && !A->Flags.ColorFill)
        return STATUS_NOT_SUPPORTED;
    if (A->DmaSize < DMA_USED || A->PatchLocationListOutSize < 2)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    w = (LONG)to->Alloc->Info.Width;
    h = (LONG)to->Alloc->Info.Height;
    whole.left = whole.top = 0;             /* the target as the desktop sees it */
    whole.right = rot == D3DKMDT_VPPR_ROTATE90 || rot == D3DKMDT_VPPR_ROTATE270 ? h : w;
    whole.bottom = rot == D3DKMDT_VPPR_ROTATE90 || rot == D3DKMDT_VPPR_ROTATE270 ? w : h;
    dst = A->DstRect;
    src = A->SrcRect;
    if (to->Alloc->Info.Kind == T550_ALLOC_PRIMARY && !IsPrimary(to) && !(so && IsPrimary(so))) {
        rot = turn = op = D3DKMDT_VPPR_IDENTITY;        /* a program's own upright picture: turned when it is shown */
        whole.right = w;
        whole.bottom = h;
    }
    if (rot != D3DKMDT_VPPR_IDENTITY && so && !A->Flags.ColorFill && IsPrimary(so)) {
        Turn(&src, rot, (LONG)so->Alloc->Info.Width, (LONG)so->Alloc->Info.Height);
        if (IsPrimary(to)) {
            op = D3DKMDT_VPPR_IDENTITY;     /* a move on the screen: both are turned the same way */
        } else {                            /* from the screen into an upright picture: the way back */
            turn = D3DKMDT_VPPR_IDENTITY;
            op = rot == D3DKMDT_VPPR_ROTATE90 ? D3DKMDT_VPPR_ROTATE270 :
                 rot == D3DKMDT_VPPR_ROTATE270 ? D3DKMDT_VPPR_ROTATE90 : rot;
            whole.right = w;
            whole.bottom = h;
        }
    }
    Turn(&dst, turn, w, h);
    for (i = A->MultipassOffset; i < A->SubRectCnt; i++) {
        OP *o = (OP *)priv;
        RECT c = A->pDstSubRects[i];

        if (!Cut(&c, &A->DstRect) || !Cut(&c, &whole))
            continue;
        if (left < sizeof(OP))
            break;
        Turn(&c, turn, w, h);
        RtlZeroMemory(o, sizeof(*o));
        o->Kind = A->Flags.ColorFill ? OP_FILL : OP_COPY;
        o->Size = sizeof(OP);
        o->Rect.SrcIndex = DXGK_PRESENT_SOURCE_INDEX;
        o->Rect.DstIndex = DXGK_PRESENT_DESTINATION_INDEX;
        /* where they are now; Windows calls RPatch only if they have moved by the time the job is sent */
        if (!A->Flags.ColorFill)
            o->Src = (ULONGLONG)A->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].PhysicalAddress.QuadPart;
        o->Dst = (ULONGLONG)A->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].PhysicalAddress.QuadPart;
        if (so && !A->Flags.ColorFill) {
            o->Rect.SrcPitch = so->Alloc->Info.Pitch;
            o->Rect.SrcW = so->Alloc->Info.Width;
            o->Rect.SrcH = so->Alloc->Info.Height;
        }
        o->Rect.DstPitch = to->Alloc->Info.Pitch;
        o->Rect.DstW = to->Alloc->Info.Width;
        o->Rect.DstH = to->Alloc->Info.Height;
        o->Rect.SrcRect = src;
        o->Rect.DstRect = dst;
        o->Rect.Clip = c;
        o->Rect.Color = A->Color;
        o->Rect.Rotation = (ULONG)op;
        priv += sizeof(OP);
        left -= sizeof(OP);
    }
    if (priv != (UCHAR *)A->pDmaBufferPrivateData) {
        ULONG k;

        for (k = DXGK_PRESENT_SOURCE_INDEX; k <= DXGK_PRESENT_DESTINATION_INDEX; k++) {
            if (k == DXGK_PRESENT_SOURCE_INDEX && (!so || A->Flags.ColorFill))
                continue;
            RtlZeroMemory(A->pPatchLocationListOut, sizeof(*A->pPatchLocationListOut));
            A->pPatchLocationListOut->AllocationIndex = k;
            A->pPatchLocationListOut++;
        }
        A->pDmaBufferPrivateData = priv;
        A->pDmaBuffer = (UCHAR *)A->pDmaBuffer + DMA_USED;
    }
    if (i < A->SubRectCnt) {
        A->MultipassOffset = i;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    return STATUS_SUCCESS;
}

/* the allocations have their final places now */
static NTSTATUS APIENTRY RPatch(const HANDLE Adapter, const DXGKARG_PATCH *A)
{
    ULONG at = A->DmaBufferPrivateDataSubmissionStartOffset;
    const ULONG end = min(A->DmaBufferPrivateDataSubmissionEndOffset, A->DmaBufferPrivateDataSize);

    UNREFERENCED_PARAMETER(Adapter);
    (VOID)T('PATC', at << 16 | end, (NTSTATUS)A->AllocationListSize);
    if (!A->pDmaBufferPrivateData)
        return STATUS_SUCCESS;
    while (at < end && end - at >= sizeof(OP)) {
        OP *o = (OP *)((UCHAR *)A->pDmaBufferPrivateData + at);

        if (o->Size < sizeof(OP))
            break;
        if (o->Kind == OP_COPY || o->Kind == OP_FILL) {
            if (o->Rect.SrcIndex >= A->AllocationListSize || o->Rect.DstIndex >= A->AllocationListSize)
                return STATUS_INVALID_PARAMETER;
            if (o->Kind == OP_COPY)
                o->Src = (ULONGLONG)A->pAllocationList[o->Rect.SrcIndex].PhysicalAddress.QuadPart + o->Rect.SrcOffset;
            o->Dst = (ULONGLONG)A->pAllocationList[o->Rect.DstIndex].PhysicalAddress.QuadPart + o->Rect.DstOffset;
        } else if (o->Kind == OP_DRAW) {
            DRAW_OP            *w = (DRAW_OP *)o;
            const T550_TEXTURE *t = (const T550_TEXTURE *)(&w->D + 1);
            ULONG               i;

            if (w->D.Index >= A->AllocationListSize)
                return STATUS_INVALID_PARAMETER;
            w->Dst = (ULONGLONG)A->pAllocationList[w->D.Index].PhysicalAddress.QuadPart;
            if (w->D.ZFormat != 0) {
                if (w->D.ZIndex >= A->AllocationListSize)
                    return STATUS_INVALID_PARAMETER;
                w->Z = (ULONG)A->pAllocationList[w->D.ZIndex].PhysicalAddress.QuadPart;
            }
            for (i = 0; i < w->D.Textures; i++) {
                if (t[i].Index >= A->AllocationListSize)
                    return STATUS_INVALID_PARAMETER;
                w->Tex[i] = (ULONG)A->pAllocationList[t[i].Index].PhysicalAddress.QuadPart;
            }
            for (i = 0; i < w->D.More; i++) {
                const ULONG n = DrawOthers(&w->D)[i].Index;

                if (n >= A->AllocationListSize)
                    return STATUS_INVALID_PARAMETER;
                w->Other[i] = (ULONG)A->pAllocationList[n].PhysicalAddress.QuadPart;
            }
        }
        at += o->Size;
    }
    return STATUS_SUCCESS;
}

/* ---- jobs of the Direct3D part (t550gpu.h) ---- */

/* is the picture inside its allocation?  Gives that allocation */
static const DXGK_ALLOCATIONLIST *PicIn(const DXGKARG_RENDER *A, const T550_PIC *p)
{
    const DXGK_ALLOCATIONLIST *l;
    const OPENED *o;

    if (p->Index >= A->AllocationListSize)
        return NULL;
    l = &A->pAllocationList[p->Index];
    o = l->hDeviceSpecificAllocation;
    if (!o || p->Width == 0 || p->Height == 0 || p->Width > 8192 || p->Height > 8192 || p->Pitch < p->Width * 4 || p->Pitch > 0x20000 ||
        (p->Pitch & 127) != 0 || (p->Offset & 127) != 0 || p->Offset + (ULONGLONG)p->Pitch * p->Height > o->Alloc->Info.Bytes)
        return NULL;
    return l;
}

static BOOLEAN BoxIn(RECT *r, const T550_BOX *b, const T550_PIC *p)
{
    r->left = b->Left;
    r->top = b->Top;
    r->right = b->Right;
    r->bottom = b->Bottom;
    return RectIn(r, p->Width, p->Height);
}

/*
 * One job -> one order.  The numbers come from a program: everything is checked.  A place that is not known yet
 * (SegmentId 0) is filled in by RPatch.
 */
static BOOLEAN MakeOrder(const DXGKARG_RENDER *A, const UCHAR *Cmd, ULONG Bytes, OP *o)
{
    const T550_CMD_COPY_DATA *c = (const T550_CMD_COPY_DATA *)Cmd;
    const T550_CMD_FILL_DATA *f = (const T550_CMD_FILL_DATA *)Cmd;
    const BOOLEAN copy = c->Head.Kind == T550_CMD_COPY;
    const DXGK_ALLOCATIONLIST *s = NULL, *d;
    const T550_PIC *p;

    if (!(copy && Bytes >= sizeof(*c)) && !(c->Head.Kind == T550_CMD_FILL && Bytes >= sizeof(*f)))
        return FALSE;
    RtlZeroMemory(o, sizeof(*o));
    o->Kind = copy ? OP_COPY : OP_FILL;
    o->Size = sizeof(OP);
    p = copy ? &c->Dst : &f->Dst;
    d = PicIn(A, p);
    if (!d || !BoxIn(&o->Rect.DstRect, copy ? &c->DstRect : &f->Rect, p))
        return FALSE;
    o->Rect.Clip = o->Rect.DstRect;
    o->Rect.DstIndex = p->Index;
    o->Rect.DstOffset = p->Offset;
    o->Rect.DstPitch = p->Pitch;
    o->Rect.DstW = p->Width;
    o->Rect.DstH = p->Height;
    o->Rect.Rotation = D3DKMDT_VPPR_IDENTITY;
    o->Dst = (ULONGLONG)d->PhysicalAddress.QuadPart + p->Offset;
    if (copy) {
        s = PicIn(A, &c->Src);
        if (!s || !BoxIn(&o->Rect.SrcRect, &c->SrcRect, &c->Src))
            return FALSE;
        o->Rect.SrcIndex = c->Src.Index;
        o->Rect.SrcOffset = c->Src.Offset;
        o->Rect.SrcPitch = c->Src.Pitch;
        o->Rect.SrcW = c->Src.Width;
        o->Rect.SrcH = c->Src.Height;
        o->Src = (ULONGLONG)s->PhysicalAddress.QuadPart + c->Src.Offset;
    } else {
        o->Rect.SrcIndex = p->Index;
        o->Rect.Color = f->Color;
    }
    return TRUE;
}

/* an allocation of the list, if End bytes fit into it */
static const DXGK_ALLOCATIONLIST *ListIn(const DXGKARG_RENDER *A, ULONG Index, ULONGLONG End)
{
    const OPENED *o;

    if (Index >= A->AllocationListSize || End == 0)
        return NULL;
    o = A->pAllocationList[Index].hDeviceSpecificAllocation;
    return o && End <= o->Alloc->Info.Bytes ? &A->pAllocationList[Index] : NULL;
}

/* numbers or a program; Cmd is our own copy already */
static BOOLEAN MakeItem(ITEM_OP *o, ULONG Bytes, DRAW_ITEM *i)
{
    if (o->IsCode && !DrawReadCode((const ULONGLONG *)o->Data, Bytes, o->Code.Pixel, &o->Code))
        return FALSE;
    o->Bytes = Bytes;
    i->Data = o->Data;
    i->Bytes = Bytes;
    i->Pa = 0;
    i->IsCode = o->IsCode;
    i->Code = o->Code;
    return TRUE;
}

static BOOLEAN MakeDraw(const DXGKARG_RENDER *A, DRAW_OP *o, ULONG Bytes, const DRAW_ITEM *Items, ULONG Count)
{
    const T550_TEXTURE        *t = (const T550_TEXTURE *)(&o->D + 1);
    const DXGK_ALLOCATIONLIST *l;
    ULONG                      i;

    if (!Items || !DrawCheck(&o->D, Bytes, Items, Count))
        return FALSE;
    l = ListIn(A, o->D.Index, DrawTargetEnd(&o->D));
    if (!l)
        return FALSE;
    o->Dst = (ULONGLONG)l->PhysicalAddress.QuadPart;
    if (o->D.ZFormat != 0) {
        l = ListIn(A, o->D.ZIndex, DrawDepthEnd(&o->D));
        if (!l)
            return FALSE;
        o->Z = (ULONG)l->PhysicalAddress.QuadPart;
    }
    for (i = 0; i < o->D.Textures; i++) {
        l = ListIn(A, t[i].Index, DrawTextureEnd(&t[i]));
        if (!l)
            return FALSE;
        o->Tex[i] = (ULONG)l->PhysicalAddress.QuadPart;
    }
    for (i = 0; i < o->D.More; i++) {
        l = ListIn(A, DrawOthers(&o->D)[i].Index, DrawOtherEnd(&o->D, i));
        if (!l)
            return FALSE;
        o->Other[i] = (ULONG)l->PhysicalAddress.QuadPart;
    }
    return TRUE;
}

/* copies from the program's memory: once into our own, then only that counts */
static BOOLEAN Take(VOID *To, const DXGKARG_RENDER *A, ULONG At, ULONG Bytes)
{
    __try {
        RtlCopyMemory(To, (const UCHAR *)A->pCommand + At, Bytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }
    return TRUE;
}

static NTSTATUS RenderJobs(DXGKARG_RENDER *A, UCHAR *Priv, UCHAR **End, DRAW_ITEM **Items, ULONG *Used)
{
    __declspec(align(8)) UCHAR cmd[sizeof(T550_CMD_COPY_DATA)];
    const T550_CMD *h = (const T550_CMD *)cmd;
    ULONG           at = 0, left = A->DmaBufferPrivateDataSize, items = 0, size;

    C_ASSERT(sizeof(T550_CMD_COPY_DATA) >= sizeof(T550_CMD_FILL_DATA) && sizeof(T550_CMD_COPY_DATA) >= sizeof(T550_CMD_ITEM_DATA));
#define USE(i) Used[(i) / 32] |= 1u << ((i) % 32)
    while (at < A->CommandLength) {
        const ULONG rest = A->CommandLength - at;

        if (rest < sizeof(T550_CMD) || !Take(cmd, A, at, min(rest, (ULONG)sizeof(cmd))))
            return STATUS_INVALID_USER_BUFFER;
        if (h->Size < sizeof(T550_CMD) || h->Size > rest || (h->Size & 7) != 0)
            return STATUS_ILLEGAL_INSTRUCTION;
        if (h->Kind == T550_CMD_DATA || h->Kind == T550_CMD_CODE) {
            const T550_CMD_ITEM_DATA *c = (const T550_CMD_ITEM_DATA *)cmd;
            ITEM_OP                  *o = (ITEM_OP *)Priv;

            if (h->Size < sizeof(*c) || c->Bytes == 0 || c->Bytes > h->Size - sizeof(*c) || items >= T550_ITEMS_MAX)
                return STATUS_ILLEGAL_INSTRUCTION;
            size = (FIELD_OFFSET(ITEM_OP, Data) + c->Bytes + 15) & ~15u;
            size = max(size, (ULONG)((sizeof(OP) + 15) & ~15u));
            if (left < size)
                return STATUS_ILLEGAL_INSTRUCTION;
            if (!*Items) {
#pragma warning(suppress: 4996)
                *Items = ExAllocatePoolWithTag(NonPagedPoolNx, T550_ITEMS_MAX * sizeof(DRAW_ITEM), R_TAG);
                if (!*Items)
                    return STATUS_NO_MEMORY;
            }
            RtlZeroMemory(o, FIELD_OFFSET(ITEM_OP, Data));
            o->Kind = OP_ITEM;
            o->Size = size;
            o->IsCode = h->Kind == T550_CMD_CODE;
            o->Code.Pixel = c->Pixel != 0;
            if (!Take(o->Data, A, at + sizeof(*c), c->Bytes))
                return STATUS_INVALID_USER_BUFFER;
            if (!MakeItem(o, c->Bytes, &(*Items)[items++]))
                return STATUS_ILLEGAL_INSTRUCTION;
        } else if (h->Kind == T550_CMD_DRAW) {
            DRAW_OP *o = (DRAW_OP *)Priv;
            ULONG    i, bytes = h->Size;

            size = (FIELD_OFFSET(DRAW_OP, D) + bytes + 15) & ~15u;
            if (bytes < sizeof(o->D) || bytes > sizeof(o->D) + T550_TEXTURES * sizeof(T550_TEXTURE) + (T550_TARGETS - 1) * sizeof(T550_TARGET) || left < size)
                return STATUS_ILLEGAL_INSTRUCTION;
            RtlZeroMemory(o, FIELD_OFFSET(DRAW_OP, D));
            o->Kind = OP_DRAW;
            o->Size = size;
            if (!Take(&o->D, A, at, bytes))
                return STATUS_INVALID_USER_BUFFER;
            if (!MakeDraw(A, o, bytes, *Items, items))
                return STATUS_ILLEGAL_INSTRUCTION;
            USE(o->D.Index);
            if (o->D.ZFormat != 0)
                USE(o->D.ZIndex);
            for (i = 0; i < o->D.Textures; i++)
                USE(((const T550_TEXTURE *)(&o->D + 1))[i].Index);
            for (i = 0; i < o->D.More; i++)
                USE(DrawOthers(&o->D)[i].Index);
        } else {
            OP *o = (OP *)Priv;

            size = (sizeof(OP) + 15) & ~15u;
            if (left < size || !MakeOrder(A, cmd, min(h->Size, (ULONG)sizeof(cmd)), o))
                return STATUS_ILLEGAL_INSTRUCTION;
            o->Size = size;
            USE(o->Rect.DstIndex);
            USE(o->Rect.SrcIndex);
        }
        at += h->Size;
        Priv += size;
        left -= size;
    }
#undef USE
    *End = Priv;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RRender(const HANDLE Context, DXGKARG_RENDER *A)
{
    ULONG      used[LIST_MAX / 32] = {0}, i, patches = A->PatchLocationListOutSize;
    UCHAR     *end = A->pDmaBufferPrivateData;
    DRAW_ITEM *items = NULL;
    NTSTATUS   st;

    UNREFERENCED_PARAMETER(Context);
    if (A->DmaSize < DMA_USED || A->DmaBufferPrivateDataSize < PRIV_BYTES)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;         /* Windows comes again with an empty one */
    if (A->AllocationListSize > LIST_MAX || A->CommandLength > DMA_BYTES)
        return STATUS_ILLEGAL_INSTRUCTION;
    st = RenderJobs(A, end, &end, &items, used);
    if (items)
        ExFreePoolWithTag(items, R_TAG);
    if (!NT_SUCCESS(st))
        return st;
    /* one entry for every allocation that is used: RPatch finds the places in the orders themselves */
    for (i = 0; i < A->AllocationListSize; i++) {
        if (!(used[i / 32] >> (i % 32) & 1))
            continue;
        if (patches-- == 0)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        RtlZeroMemory(A->pPatchLocationListOut, sizeof(*A->pPatchLocationListOut));
        A->pPatchLocationListOut->AllocationIndex = i;
        A->pPatchLocationListOut++;
    }
    A->pDmaBufferPrivateData = end;
    A->pDmaBuffer = (UCHAR *)A->pDmaBuffer + DMA_USED;
    return STATUS_SUCCESS;
}

/* ---- things this chip or this stage does not have ---- */

static NTSTATUS APIENTRY RSwizzleGet(const HANDLE Adapter, DXGKARG_ACQUIRESWIZZLINGRANGE *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY RSwizzlePut(const HANDLE Adapter, const DXGKARG_RELEASESWIZZLINGRANGE *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY RPalette(const HANDLE Adapter, const DXGKARG_SETPALETTE *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
}

/* only numbers of the Direct3D part for the report; the data is a copy that Windows has made */
static NTSTATUS APIENTRY REscape(const HANDLE Adapter, const DXGKARG_ESCAPE *A)
{
    RENDER *R = ((SCREEN *)Adapter)->Render;
    KLOCK_QUEUE_HANDLE q;
    T550_STAT in;
    ULONG i, to = T550_STATS;

    if (R && A->pPrivateDriverData && A->PrivateDriverDataSize == sizeof(T550_LONG)) {
        const T550_LONG *l = A->pPrivateDriverData;     /* pageable: not to be touched with the lock held */
        const ULONG      key = l->Key;
        BOOLEAN          mine = FALSE;

        if (l->Magic != T550_LONG_MAGIC)
            return STATUS_INVALID_PARAMETER;
        KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
        for (to = 0; to < T550_LONGS && R->Long[to].Magic != 0 && R->Long[to].Key != key; to++) {
        }
        if (to < T550_LONGS && R->Long[to].Magic != 1) {        /* a later drawing with the same program replaces an earlier one */
            R->Long[to].Magic = 1;                      /* taken, not filled yet: the app leaves it out */
            R->Long[to].Key = key;
            mine = TRUE;
        }
        KeReleaseInStackQueuedSpinLock(&q);
        if (mine) {
            T550_LONG *t = &R->Long[to];

            RtlCopyMemory(&t->Words, &l->Words, sizeof(*l) - FIELD_OFFSET(T550_LONG, Words));
            t->Key = key;
            for (i = 0; i < sizeof(t->Name); i++)
                t->Name[i] = i == sizeof(t->Name) - 1 ? 0 : t->Name[i] != 0 && (t->Name[i] < 33 || t->Name[i] > 126) ? '?' : t->Name[i];
            KeMemoryBarrier();
            t->Magic = T550_LONG_MAGIC;
        }
        return STATUS_SUCCESS;
    }
    if (R && A->pPrivateDriverData && A->PrivateDriverDataSize == sizeof(T550_BAD)) {
        const T550_BAD *b = A->pPrivateDriverData;
        T550_BAD       *t;

        if (b->Magic != T550_BAD_MAGIC)
            return STATUS_INVALID_PARAMETER;
        t = &R->Untranslated[b->Name[0] == 'd' && b->Name[1] == 'w' && b->Name[2] == 'm' ? 0 : 1];
        if (InterlockedCompareExchange((volatile LONG *)&t->Magic, 1, 0) == 0) {        /* only the first one */
            RtlCopyMemory(&t->Error, &b->Error, sizeof(*b) - FIELD_OFFSET(T550_BAD, Error));
            for (i = 0; i < sizeof(t->Name); i++)
                t->Name[i] = i == sizeof(t->Name) - 1 ? 0 : t->Name[i] != 0 && (t->Name[i] < 33 || t->Name[i] > 126) ? '?' : t->Name[i];
            KeMemoryBarrier();
            t->Magic = T550_BAD_MAGIC;
        }
        return STATUS_SUCCESS;
    }
    if (!R || !A->pPrivateDriverData || A->PrivateDriverDataSize != sizeof(in))
        return STATUS_NOT_SUPPORTED;
    RtlCopyMemory(&in, A->pPrivateDriverData, sizeof(in));
    if (in.Magic != T550_STAT_MAGIC)
        return STATUS_NOT_SUPPORTED;
    for (i = 0; i < sizeof(in.Name); i++) {
        if (i == sizeof(in.Name) - 1)
            in.Name[i] = 0;
        else if (in.Name[i] != 0 && (in.Name[i] < 33 || in.Name[i] > 126))
            in.Name[i] = '?';
    }
    KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
    for (i = 0; i < T550_STATS; i++) {              /* its old line, else a free one, else the last one */
        if (R->Stat[i].Magic != 0 && RtlEqualMemory(R->Stat[i].Name, in.Name, sizeof(in.Name))) {
            to = i;
            break;
        }
        if (R->Stat[i].Magic == 0 && to == T550_STATS)
            to = i;
    }
    if (to == T550_STATS)
        to = T550_STATS - 1;
    R->Stat[to] = in;
    KeReleaseInStackQueuedSpinLock(&q);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY RStopCapture(const HANDLE Adapter, const DXGKARG_STOPCAPTURE *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
}

/* ---- start and stop ---- */

static VOID RenderStop(SCREEN *s)
{
    RENDER *R = s->Render;
    KLOCK_QUEUE_HANDLE q;
    ULONG i;

    if (!R)
        return;
    KeAcquireInStackQueuedSpinLock(&R->Spin, &q);
    R->Stop = TRUE;
    KeReleaseInStackQueuedSpinLock(&q);
    (VOID)KeSetEvent(&R->Work, IO_NO_INCREMENT, FALSE);
    (VOID)KeSetEvent(&R->Quit, IO_NO_INCREMENT, FALSE);
    for (i = 0; i < THREADS; i++) {
        if (R->Thread[i]) {
            (VOID)KeWaitForSingleObject(R->Thread[i], Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(R->Thread[i]);
        }
    }
    LockScreen(s);
    FlipLeave(&s->Flip, TRUE);          /* off Windows' memory before it is given back */
    UnlockScreen(s);
    s->Render = NULL;
    AdrenoStop(&R->Chip);
    KeFlushQueuedDpcs();                /* a late interrupt message may still be on its way (RDpc) */
    if (R->BeatCb)
        ObDereferenceObject(R->BeatCb);
    if (R->BoostCb)
        ObDereferenceObject(R->BoostCb);
    R->BeatCb = R->BoostCb = NULL;
    if (R->Pm4)
        ExFreePoolWithTag(R->Pm4, R_TAG);
    if (R->Pfp)
        ExFreePoolWithTag(R->Pfp, R_TAG);
    if (R->MapVa)
        MmFreeMappingAddress(R->MapVa, R_TAG);
    if (R->Mdl)
        IoFreeMdl(R->Mdl);
    if (R->Chip.LeftOn)
        return;                         /* the chip did not stop and may still write: nothing is given back */
    if (R->Mem && !R->Reserved)
        MmFreeContiguousMemorySpecifyCache(R->Mem, R->Size + (R->Upload ? UPLOAD_BYTES + LISTS_BYTES : 0), MmWriteCombined);
    ExFreePoolWithTag(R, R_TAG);
}

static DRIVER_INITIALIZATION_DATA g_Shared;     /* the functions of the display-only mode */

/* one microcode file from System32\\drivers, whole and with the right check sum */
static ULONG *ReadCode(PCWSTR Path, ULONG Bytes, ULONG Crc)
{
    UNICODE_STRING n;
    OBJECT_ATTRIBUTES a;
    IO_STATUS_BLOCK io;
    HANDLE h;
    ULONG *p;

    RtlInitUnicodeString(&n, Path);
    InitializeObjectAttributes(&a, &n, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &a, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0)))
        return NULL;
#pragma warning(suppress: 4996)
    p = ExAllocatePoolWithTag(NonPagedPoolNx, Bytes, R_TAG);
    if (p && (!NT_SUCCESS(ZwReadFile(h, NULL, NULL, NULL, &io, p, Bytes, NULL, NULL)) || io.Information != Bytes ||
              AdrenoCrc32((const UCHAR *)p, Bytes) != Crc)) {
        ExFreePoolWithTag(p, R_TAG);
        p = NULL;
    }
    ZwClose(h);
    return p;
}

/* the T550's own screen, as in flip.c: only there may the chip's addresses be touched */
static BOOLEAN IsTablet(const SCREEN *s)
{
    return s->Info.PhysicAddress.QuadPart == 0x8E000000 && s->Info.Width == 768 && s->Info.Height == 1024 && s->Info.Pitch == 3072;
}

static BOOLEAN StartChip(RENDER *R)
{
    if (!R->Pm4)
        R->Pm4 = ReadCode(L"\\SystemRoot\\System32\\drivers\\t550pm4.bin", AD_PM4_BYTES, AD_PM4_CRC);
    if (!R->Pfp)
        R->Pfp = ReadCode(L"\\SystemRoot\\System32\\drivers\\t550pfp.bin", AD_PFP_BYTES, AD_PFP_CRC);
    if (!R->Pm4 || !R->Pfp) {
        R->Chip.Why = AD_FILES;
        return FALSE;
    }
    return AdrenoStart(&R->Chip, R->Pm4, R->Pfp);
}

/* sleep: the chip loses its power and its registers; afterwards it starts anew */
static NTSTATUS RSetPower(const PVOID Context, ULONG Uid, DEVICE_POWER_STATE State, POWER_ACTION Action)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;
    NTSTATUS st;

    if (Uid == DISPLAY_ADAPTER_HW_ID && State != PowerDeviceD0 && R && R->HasChip) {
        st = g_Shared.DxgkDdiSetPowerState(Context, Uid, State, Action);    /* back to buffer 0 */
        LockChip(R);
        AdrenoStop(&R->Chip);
        UnlockChip(R);
        return st;
    }
    if (Uid == DISPLAY_ADAPTER_HW_ID && State == PowerDeviceD0 && R && R->HasChip) {
        LockChip(R);
        if (!R->Chip.On && !R->Chip.LeftOn)
            (VOID)StartChip(R);         /* without it the processor goes on, slowly */
        UnlockChip(R);
        (VOID)InterlockedExchange(&R->Dirty, 1);
    }
    return g_Shared.DxgkDdiSetPowerState(Context, Uid, State, Action);
}

BOOLEAN RenderHasChip(SCREEN *s)
{
    return s->Render && s->Render->HasChip;
}

static BOOLEAN HasInterrupt(SCREEN *s)
{
    DXGK_DEVICE_INFO info;
    const CM_RESOURCE_LIST *l;
    ULONG i;

    RtlZeroMemory(&info, sizeof(info));
    if (!NT_SUCCESS(s->Dxgk.DxgkCbGetDeviceInformation(s->Dxgk.DeviceHandle, &info)))
        return FALSE;
    l = info.TranslatedResourceList;
    if (!l || l->Count == 0)
        return FALSE;
    for (i = 0; i < l->List[0].PartialResourceList.Count; i++) {
        if (l->List[0].PartialResourceList.PartialDescriptors[i].Type == CmResourceTypeInterrupt)
            return TRUE;
    }
    return FALSE;
}

/* the block that t550pep has kept free since the start of Windows (t550ioctl.h) */
static BOOLEAN BootMemory(RENDER *R)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(T550_GPU_MEM_CALLBACK);
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT cb;
    T550_GPU_MEM m;

    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&cb, &oa, FALSE, TRUE)))
        return FALSE;
    RtlZeroMemory(&m, sizeof(m));
    m.Size = sizeof(m);
    ExNotifyCallback(cb, &m, NULL);
    ObDereferenceObject(cb);
    if (!m.Va || m.Bytes < 16 << 20)
        return FALSE;
    R->Mem = m.Va;
    R->Pa = m.Pa;
    R->Size = m.Bytes;
    return TRUE;
}

#ifdef T550_SIM
/*
 * Emulator: the question for 400 MHz needs no chip. This driver answers it itself, once with a name as 1.0.48 made it
 * and once with one that stays (t550plat since 1.0.49). Registry Live\SimSpeed: bit 0 / bit 1 = the answer came.
 */
static CALLBACK_FUNCTION SimAnswer;
static VOID SimAnswer(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    T550_GPU_SPEED *m = Argument1;

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Argument2);
    if (m && m->Size == sizeof(*m) && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        m->Ok = m->Want;
        m->DegC = 42;
    }
}

static VOID SimSpeed(RENDER *R)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(T550_GPU_SPEED_CALLBACK);
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT cb;
    ULONG i, got = 0;
    HANDLE k;

    for (i = 0; i < 2; i++) {
        PVOID reg;

        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | (i ? OBJ_PERMANENT : 0), NULL, NULL);
        if (!NT_SUCCESS(ExCreateCallback(&cb, &oa, TRUE, TRUE))) {
            got |= 0x100u << i;
            continue;
        }
        reg = ExRegisterCallback(cb, SimAnswer, R);
        if (!reg)
            got |= 0x1000u << i;
        if (AskSpeed(R, 1) && R->DegC == 42)
            got |= 1u << i;
        if (reg)
            ExUnregisterCallback(reg);
        ObDereferenceObject(cb);
    }
    k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
    if (k) {
        RegPut(k, L"SimSpeed", got);
        ZwClose(k);
    }
}
#endif

/*
 * Drawing through the chip's own memory and the depth test are tried on their own: if something is wrong or the chip
 * hangs, everything is drawn without it, as before. FALSE = the chip does not come back after a hang.
 */
static BOOLEAN StartDepth(RENDER *R)
{
    BOOLEAN ok;

    if ((R->NoDepth && R->NoTiles) || !DrawOwn(R->Lists, R->ListsPa, R->Own))
        return TRUE;
    ok = DepthTrial(R->Upload, R->UploadPa, R->Lists + LISTS_AT, R->ListsPa + LISTS_AT, R->Own, R->Words, AD_WORDS, TrialRun, R, &R->DepthTrial);
    R->HasTiles = R->DepthTrial.Good >= DEPTH_LAYERS;
    R->HasDepth = ok && !R->NoDepth;
    /* a first guess, from reports of the tablet; measured once the chip runs at its full speed */
    R->Cost.Opaque = 3500;
    R->Cost.Blend = 7500;
    R->Cost.Layer = 2700;
    R->Cost.Tile = 150000;
    R->Cost.Job = 10000;
    R->Cost.Load = 100000;
    if (R->HasChip && !R->Chip.On && !StartChip(R))
        return FALSE;
    if (!FormatTrial(R->Upload, R->UploadPa, R->Own, R->Words, TrialRun, R, &R->FormatTrial) && R->HasChip && !R->Chip.On)
        return StartChip(R);
    return TRUE;
}

/* clearing by the chip, tried before it is used: every byte of an area, and a page on each side of it. FALSE = the chip is gone */
static BOOLEAN BlankTrial(RENDER *R)
{
    volatile ULONG *m = (volatile ULONG *)R->Upload;
    const ULONG     line = PAGE_SIZE / 4, rows = 30, words = (rows + 2) * line;
    AD_COPY         c;
    ULONG           i, bad = 0;

    C_ASSERT(32 * PAGE_SIZE <= UPLOAD_BYTES);
    RtlZeroMemory(R->Lists + BLANK_AT, PAGE_SIZE);
    for (i = 0; i < words; i++)
        m[i] = i ^ 0xA5C3F00D;
    KeMemoryBarrier();
    if (!Blank(R, R->UploadPa + PAGE_SIZE, rows, &c))
        return TRUE;
    if (!AdrenoCopy(&R->Chip, &c, 1))
        return StartChip(R);
    for (i = 0; i < words; i++)
        bad += m[i] != (i >= line && i < (rows + 1) * line ? 0 : i ^ 0xA5C3F00D);
    R->CanBlank = bad == 0;
    return TRUE;
}

static NTSTATUS RenderStart(SCREEN *s)
{
    static const ULONG mb[] = {64, 48, 32, 24, 16};
    KSTART_ROUTINE *const run[THREADS] = {Worker, Beat, Saver};
    PHYSICAL_ADDRESS lo, hi, any;
    OBJECT_ATTRIBUTES oa;
    RENDER *R;
    ULONG i;

    if (!HasInterrupt(s))
        return STATUS_DEVICE_CONFIGURATION_ERROR;       /* firmware older than v0.61 */
#pragma warning(suppress: 4996)
    R = ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*R), R_TAG);
    if (!R)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(R, sizeof(*R));
    KeInitializeSpinLock(&R->Spin);
    KeInitializeEvent(&R->Work, SynchronizationEvent, FALSE);
    KeInitializeEvent(&R->Quit, NotificationEvent, FALSE);
    KeInitializeEvent(&R->Idle, NotificationEvent, TRUE);
    KeInitializeEvent(&R->ChipLock, SynchronizationEvent, TRUE);
    R->BeatCb = T550SigOpen(T550_SIG_BEAT);
    R->BoostCb = T550SigOpen(T550_SIG_BOOST);
    s->Render = R;
    {
        HANDLE k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);

        R->NoDirect = RegGet(k, L"NoDirect") != 0;
        R->NoFast = RegGet(k, L"NoFast") != 0;
        R->NoDepth = RegGet(k, L"NoDepth") != 0;
        R->NoTiles = RegGet(k, L"NoTiles") != 0;
        if (k)
            ZwClose(k);
    }
    lo.QuadPart = 0;
    hi.QuadPart = 0xFFFFFFFF;
    any.QuadPart = 0;
    if (BootMemory(R))
        R->Reserved = TRUE;
    for (i = 0; i < ARRAYSIZE(mb) && !R->Mem; i++) {
        R->Size = (SIZE_T)mb[i] << 20;
        R->Mem = MmAllocateContiguousMemorySpecifyCache(R->Size, lo, hi, any, MmWriteCombined);
    }
    if (R->Mem) {
        if (!R->Reserved)
            R->Pa = MmGetPhysicalAddress(R->Mem);
        RtlZeroMemory(R->Mem, R->Size);                 /* nothing of other programs may show up in it */
        R->Size -= UPLOAD_BYTES + LISTS_BYTES;
        R->Upload = R->Mem + R->Size;
        R->UploadPa = (ULONG)R->Pa.QuadPart + (ULONG)R->Size;
        R->Lists = R->Upload + UPLOAD_BYTES;
        R->ListsPa = R->UploadPa + UPLOAD_BYTES;
    }
    R->Mdl = IoAllocateMdl(NULL, CHUNK, FALSE, FALSE, NULL);
    R->MapVa = MmAllocateMappingAddress(CHUNK, R_TAG);
    if (!R->Mem || !R->Mdl || !R->MapVa) {
        RenderStop(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (IsTablet(s)) {
        R->HasChip = StartChip(R);
        if (R->HasChip && !DrawTrial(R->Upload, R->UploadPa, R->Words, TrialRun, R, &R->Trial)) {
            if (R->Chip.On) {           /* it draws, but wrong: not good enough for the desktop */
                R->Chip.Why = AD_DRAW;
                R->Chip.WhyValue = R->Trial.Bad;
            }
            R->HasChip = FALSE;
        }
        if (R->HasChip && !StartDepth(R))
            R->HasChip = FALSE;
        if (R->HasChip && !BlankTrial(R))
            R->HasChip = FALSE;
        if (!R->HasChip) {
            HANDLE k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);

            if (k) {
                RegPut(k, L"GpuOn", 0);
                RegPut(k, L"GpuWhy", R->Chip.Why);
                RegPut(k, L"GpuWhyValue", R->Chip.WhyValue);
                ZwClose(k);
            }
            SaveLast(s, STATUS_DEVICE_HARDWARE_ERROR, 0);
            RenderStop(s);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
#ifdef T550_SIM
    SimSpeed(R);
    if (!R->HasChip)
        (VOID)DrawTrial(R->Upload, R->UploadPa, R->Words, TrialRun, R, &R->Trial);
    if (!R->HasChip) {
        (VOID)StartDepth(R);
        R->Cost.Opaque = R->Cost.Blend = 100000000;     /* everything through the tiles: that way is new */
    }
#endif
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    for (i = 0; i < THREADS; i++) {
        HANDLE h;
        NTSTATUS st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, run[i], s);

        if (NT_SUCCESS(st)) {
            st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &R->Thread[i], NULL);
            ZwClose(h);
        }
        if (!NT_SUCCESS(st)) {
            RenderStop(s);
            return st;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS RStartDevice(const PVOID Context, PDXGK_START_INFO Info, PDXGKRNL_INTERFACE Dxgk, PULONG Views, PULONG Children)
{
    SCREEN *s = Context;
    NTSTATUS st = DispStartDevice(Context, Info, Dxgk, Views, Children);

    if (!NT_SUCCESS(st))
        return st;
    NameUserDriver(s, TRUE);
    st = RenderStart(s);
    {
        HANDLE k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);

        if (k) {
            RegPut(k, L"FullStatus", (ULONG)st);
            RegPut(k, L"FullOn", NT_SUCCESS(st));
            ZwClose(k);
        }
    }
    if (NT_SUCCESS(st)) {
        SaveLast(s, st, 0);
    } else {
        SaveLast(s, st, 0);
        /* the next start is a normal one again: this one has no picture of ours, so there is nothing to confirm */
        HANDLE k = RegOpen(REG_BASE, REG_OPTION_NON_VOLATILE);

        if (k) {
            RegPut(k, L"Full", T550_FULL_NOSTART);
            RegPut(k, L"FullTold", 0);
            RegPut(k, L"ArmedBoot", 0);
            (VOID)ZwFlushKey(k);
            ZwClose(k);
        }
        (VOID)DispStopDevice(Context);
    }
    return st;
}

static VOID TraceSave(ULONG Call)
{
    HANDLE k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);

    (VOID)T(Call, 0, 0);
    if (k) {
        TracePut(k);
        ZwClose(k);
    }
}

static NTSTATUS RStopDevice(const PVOID Context)
{
    TraceSave('STOP');
    RenderStop(Context);
    return DispStopDevice(Context);
}

static NTSTATUS RRemoveDevice(const PVOID Context)
{
    TraceSave('REMO');
    if (Context)
        RenderStop(Context);
    return DispRemoveDevice(Context);
}

static NTSTATUS RStopAndRelease(PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID Target, PDXGK_DISPLAY_INFORMATION Info)
{
    TraceSave('RELE');
    RenderStop(Context);
    return DispStopAndRelease(Context, Target, Info);
}

/* ---- the same calls, recorded ---- */

static NTSTATUS APIENTRY TQueryAdapterInfo(const HANDLE A, const DXGKARG_QUERYADAPTERINFO *B)
{
    return T('QINF', (ULONG)B->Type, RQueryAdapterInfo(A, B));
}

static NTSTATUS APIENTRY TCreateAllocation(const HANDLE A, DXGKARG_CREATEALLOCATION *B)
{
    return T('ALLO', B->NumAllocations, RCreateAllocation(A, B));
}

static NTSTATUS APIENTRY TStandardAllocation(const HANDLE A, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *B)
{
    return T('STDA', (ULONG)B->StandardAllocationType, RStandardAllocation(A, B));
}

static NTSTATUS APIENTRY TOpenAllocation(const HANDLE A, const DXGKARG_OPENALLOCATION *B)
{
    return T('OPEN', B->NumAllocations, ROpenAllocation(A, B));
}

static NTSTATUS APIENTRY TCreateDevice(const HANDLE A, DXGKARG_CREATEDEVICE *B)
{
    return T('CDEV', 0, RCreateDevice(A, B));
}

static NTSTATUS APIENTRY TCreateContext(const HANDLE A, DXGKARG_CREATECONTEXT *B)
{
    return T('CCTX', B->NodeOrdinal, RCreateContext(A, B));
}

static NTSTATUS APIENTRY TPaging(const HANDLE A, DXGKARG_BUILDPAGINGBUFFER *B)
{
    return T('PAGE', (ULONG)B->Operation, RPaging(A, B));
}

static NTSTATUS APIENTRY TRender(const HANDLE A, DXGKARG_RENDER *B)
{
    return T('REND', B->CommandLength, RRender(A, B));
}

static NTSTATUS APIENTRY TPresent(const HANDLE A, DXGKARG_PRESENT *B)
{
    return T('PRES', B->Flags.Value, RPresent(A, B));
}

static NTSTATUS APIENTRY TSubmit(const HANDLE A, const DXGKARG_SUBMITCOMMAND *B)
{
    return T('SUBM', B->SubmissionFenceId, RSubmit(A, B));
}

static NTSTATUS APIENTRY TPreempt(const HANDLE A, const DXGKARG_PREEMPTCOMMAND *B)
{
    return T('PREE', B->PreemptionFenceId, RPreempt(A, B));
}

static NTSTATUS APIENTRY TReset(const HANDLE A)
{
    return T('RSET', 0, RReset(A));
}

static NTSTATUS APIENTRY TSetAddress(const HANDLE A, const DXGKARG_SETVIDPNSOURCEADDRESS *B)
{
    return T('SADR', (ULONG)B->PrimaryAddress.QuadPart, RSetAddress(A, B));
}

static NTSTATUS APIENTRY TControlInterrupt(const HANDLE A, const DXGK_INTERRUPT_TYPE B, BOOLEAN C)
{
    return T('CINT', (ULONG)B | (ULONG)C << 8, RControlInterrupt(A, B, C));
}

static NTSTATUS APIENTRY TCommitVidPn(const HANDLE A, const DXGKARG_COMMITVIDPN *const B)
{
    return T('CVPN', 0, g_Shared.DxgkDdiCommitVidPn(A, B));
}

static NTSTATUS APIENTRY TIsSupportedVidPn(const HANDLE A, DXGKARG_ISSUPPORTEDVIDPN *B)
{
    return T('ISVP', 0, g_Shared.DxgkDdiIsSupportedVidPn(A, B));
}

static NTSTATUS APIENTRY TEnumVidPnCofuncModality(const HANDLE A, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const B)
{
    return T('ENUM', 0, g_Shared.DxgkDdiEnumVidPnCofuncModality(A, B));
}

static NTSTATUS APIENTRY TSetVidPnSourceVisibility(const HANDLE A, const DXGKARG_SETVIDPNSOURCEVISIBILITY *B)
{
    return T('VISI', 0, g_Shared.DxgkDdiSetVidPnSourceVisibility(A, B));
}

static NTSTATUS APIENTRY TRecommendMonitorModes(const HANDLE A, const DXGKARG_RECOMMENDMONITORMODES *const B)
{
    return T('MMOD', 0, g_Shared.DxgkDdiRecommendMonitorModes(A, B));
}

static NTSTATUS APIENTRY TRecommendFunctionalVidPn(const HANDLE A, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const B)
{
    return T('RFVP', 0, g_Shared.DxgkDdiRecommendFunctionalVidPn(A, B));
}

/* the chip's interrupt; a line that is not ours stays unanswered */
static BOOLEAN RInterrupt(const PVOID Context, ULONG Message)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;

    UNREFERENCED_PARAMETER(Message);
    if (!R || !R->Chip.On || !AdrenoIsr(&R->Chip))
        return FALSE;
    (VOID)s->Dxgk.DxgkCbQueueDpc(s->Dxgk.DeviceHandle);
    return TRUE;
}

static VOID RDpc(const PVOID Context)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;

    if (R && R->HasChip)
        AdrenoDpc(&R->Chip);
    if (s->Started)
        s->Dxgk.DxgkCbNotifyDpc(s->Dxgk.DeviceHandle);
}

VOID RenderFill(DRIVER_INITIALIZATION_DATA *d)
{
    g_Shared = *d;
    d->DxgkDdiCommitVidPn = TCommitVidPn;
    d->DxgkDdiIsSupportedVidPn = TIsSupportedVidPn;
    d->DxgkDdiEnumVidPnCofuncModality = TEnumVidPnCofuncModality;
    d->DxgkDdiSetVidPnSourceVisibility = TSetVidPnSourceVisibility;
    d->DxgkDdiRecommendMonitorModes = TRecommendMonitorModes;
    d->DxgkDdiRecommendFunctionalVidPn = TRecommendFunctionalVidPn;
    d->DxgkDdiStartDevice = RStartDevice;
    d->DxgkDdiInterruptRoutine = RInterrupt;
    d->DxgkDdiSetPowerState = RSetPower;
    d->DxgkDdiDpcRoutine = RDpc;
    d->DxgkDdiStopDevice = RStopDevice;
    d->DxgkDdiRemoveDevice = RRemoveDevice;
    d->DxgkDdiStopDeviceAndReleasePostDisplayOwnership = RStopAndRelease;
    d->DxgkDdiQueryAdapterInfo = TQueryAdapterInfo;
    d->DxgkDdiCreateDevice = TCreateDevice;
    d->DxgkDdiDestroyDevice = RDestroyDevice;
    d->DxgkDdiCreateContext = TCreateContext;
    d->DxgkDdiDestroyContext = RDestroyContext;
    d->DxgkDdiCreateAllocation = TCreateAllocation;
    d->DxgkDdiDestroyAllocation = RDestroyAllocation;
    d->DxgkDdiDescribeAllocation = RDescribeAllocation;
    d->DxgkDdiGetStandardAllocationDriverData = TStandardAllocation;
    d->DxgkDdiOpenAllocation = TOpenAllocation;
    d->DxgkDdiCloseAllocation = RCloseAllocation;
    d->DxgkDdiAcquireSwizzlingRange = RSwizzleGet;
    d->DxgkDdiReleaseSwizzlingRange = RSwizzlePut;
    d->DxgkDdiBuildPagingBuffer = TPaging;
    d->DxgkDdiPresent = TPresent;
    d->DxgkDdiRender = TRender;
    d->DxgkDdiPatch = RPatch;
    d->DxgkDdiSubmitCommand = TSubmit;
    d->DxgkDdiPreemptCommand = TPreempt;
    d->DxgkDdiQueryCurrentFence = RCurrentFence;
    d->DxgkDdiResetFromTimeout = TReset;
    d->DxgkDdiRestartFromTimeout = RRestart;
    d->DxgkDdiCollectDbgInfo = RDebugInfo;
    d->DxgkDdiSetVidPnSourceAddress = TSetAddress;
    d->DxgkDdiControlInterrupt = TControlInterrupt;
    d->DxgkDdiGetScanLine = RScanLine;
    d->DxgkDdiSetPalette = RPalette;
    d->DxgkDdiEscape = REscape;
    d->DxgkDdiStopCapture = RStopCapture;
}
