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
#include "../common/t550gpu.h"

#define R_TAG           'rD5T'
#define SEGMENT_ID      1
#define DMA_BYTES       0x10000
#define DMA_USED        16              /* a buffer without a single byte would not be submitted */
#define PRIV_BYTES      0x4000
#define QUEUE           64
#define THREADS         3
#define CHUNK           0x10000         /* most bytes per paging order: 16 pages */
#define VSYNC_100NS     166667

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
} RCONTEXT;

typedef struct _RDEVICE {
    SCREEN *Screen;
    HANDLE  Handle;
} RDEVICE;

/* ---- orders ---- */

#define OP_COPY   1                     /* a rectangle from one allocation to another */
#define OP_FILL   2                     /* a rectangle in one colour */
#define OP_PAGEIN 3                     /* ordinary pages -> segment */
#define OP_PAGEOUT 4                    /* segment -> ordinary pages */
#define OP_MOVE   5                     /* inside the segment */
#define OP_SET    6                     /* bytes in the segment, with a 32 bit pattern */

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

typedef struct _JOB {
    ULONG  Fence, Bytes;
    UCHAR *Ops;
} JOB;

typedef struct _RENDER {
    /* the segment */
    UCHAR           *Mem;
    PHYSICAL_ADDRESS Pa;
    SIZE_T           Size;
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
    volatile LONGLONG Primary;          /* physical address that is shown */
    ULONGLONG        ShownBytes;        /* of one whole screen */
    volatile LONG    Dirty;             /* the primary has changed since it was last shown */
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
} RENDER;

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

/* an order in the chip's terms; FALSE = the processor has to do it */
static BOOLEAN ForChip(RENDER *R, const OP *o, AD_COPY *c)
{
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
        R->CpuOps++;
        if (!DoOp(R, o[i]) && R->Bad++ == 0)
            R->FirstBad = *o[i];
    }
}

static VOID DoJob(RENDER *R, const JOB *j)
{
    AD_COPY   *batch = R->Batch;
    const OP  *from[AD_BATCH];
    ULONG at = 0, n = 0;
    const ULONGLONG shown = (ULONGLONG)R->Primary;
    BOOLEAN dirty = FALSE;

    while (j->Bytes - at >= sizeof(OP)) {
        const OP *o = (const OP *)(j->Ops + at);

        if (o->Size < sizeof(OP) || o->Size > j->Bytes - at) {
            R->Bad++;
            break;
        }
        if (o->Kind != OP_PAGEOUT && shown != 0) {
            const ULONGLONG bytes = o->Kind == OP_COPY || o->Kind == OP_FILL ? (ULONGLONG)o->Rect.DstPitch * o->Rect.DstH : o->Page.Bytes;

            if (o->Dst < shown + R->ShownBytes && o->Dst + bytes > shown)
                dirty = TRUE;
        }
        if (ForChip(R, o, &batch[n])) {
            from[n++] = o;
            if (n == AD_BATCH) {
                ChipRun(R, batch, from, n);
                n = 0;
            }
        } else {
            ChipRun(R, batch, from, n); /* in the order given */
            n = 0;
            R->CpuOps++;
            if (!DoOp(R, o) && R->Bad++ == 0)
                R->FirstBad = *o;
        }
        R->Ops++;
        at += o->Size;
    }
    ChipRun(R, batch, from, n);
    if (dirty)
        (VOID)InterlockedExchange(&R->Dirty, 1);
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

            DoJob(R, &j);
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

/* the primary -> the hidden buffer -> the screen; FALSE = the chip is out of use */
static BOOLEAN ShowByChip(SCREEN *s, ULONG Pa)
{
    RENDER *R = s->Render;
    LARGE_INTEGER f, t0 = KeQueryPerformanceCounter(&f), t1;
    AD_COPY c;
    BOOLEAN ok, flip = s->Flip.On && FlipWait(&s->Flip);

    RtlZeroMemory(&c, sizeof(c));
    c.Src = Pa;
    c.Dst = flip ? s->Flip.Pa[s->Flip.Front ^ 1] : s->Info.PhysicAddress.LowPart;
    c.SrcPitch = c.DstPitch = s->Info.Pitch;
    c.SrcW = c.DstW = s->Info.Width;
    c.SrcH = c.DstH = s->Info.Height;
    c.DstRect.right = (LONG)c.DstW;
    c.DstRect.bottom = (LONG)c.DstH;
    c.SrcRect = c.Clip = c.DstRect;
    c.Turn = 1;
    LockChip(R);
    ok = AdrenoCan(&c) && AdrenoCopy(&R->Chip, &c, 1);
    UnlockChip(R);
    if (!ok)
        return FALSE;
    if (flip)
        FlipShow(&s->Flip);
    t1 = KeQueryPerformanceCounter(NULL);
    R->Shows++;
    R->LongestShowUs = max(R->LongestShowUs, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
    return TRUE;
}

/* the same by the processor: slow on the tablet, only for the emulator and after a failure of the chip */
static VOID ShowByCpu(SCREEN *s, const UCHAR *From)
{
    if (s->Flip.On && FlipWait(&s->Flip)) {
        RtlCopyMemory(s->Flip.Buf[s->Flip.Front ^ 1], From, s->FbSize);
        FlipShow(&s->Flip);
    } else {
        RtlCopyMemory(s->Fb, From, s->FbSize);
    }
}

/* the numbers of this mode for the report */
static VOID FullReport(RENDER *R, HANDLE k)
{
    RegPut(k, L"FullMB", (ULONG)(R->Size >> 20));
    RegPut(k, L"FullEarlyMem", R->Reserved);
    RegPut(k, L"FullJobs", R->Jobs);
    RegPut(k, L"FullOps", R->Ops);
    RegPut(k, L"FullBad", R->Bad);
    RegPut(k, L"FullLost", R->Lost);
    RegPut(k, L"FullVsyncs", R->Vsyncs);
    RegPut(k, L"FullFlips", R->Flips);
    RegPut(k, L"FullPreempts", R->Preempts);
    RegPut(k, L"FullResets", R->Resets);
    RegPut(k, L"GpuOn", R->Chip.On != 0);
    RegPut(k, L"GpuWhy", R->Chip.Why);
    RegPut(k, L"GpuWhyValue", R->Chip.WhyValue);
    RegPut(k, L"GpuVersion", R->Chip.Version);
    RegPut(k, L"GpuOps", R->ChipOps);
    RegPut(k, L"CpuOps", R->CpuOps);
    RegPut(k, L"GpuBatches", R->Chip.Batches);
    RegPut(k, L"GpuMs", (ULONG)(R->Chip.SumUs / 1000));
    RegPut(k, L"GpuLongestUs", R->Chip.LongestUs);
    RegPut(k, L"GpuIrqs", R->Chip.Irqs);
    RegPut(k, L"GpuIrqErrors", R->Chip.IrqErrors);
    RegPut(k, L"GpuShows", R->Shows);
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
    if (s->Render)
        FullReport(s->Render, k);
    (VOID)ZwFlushKey(k);
    ZwClose(k);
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
        LiveReport(s, STATUS_SUCCESS);
        k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
        if (k) {
            FullReport(R, k);
            ZwClose(k);
        }
        if (s->Armed && s->Visible && KeQueryInterruptTime() - s->StartTime > 60 * 10000000ULL)
            GuardGood(s);
        if (five == 1 || five == 3 || five == 6 || five == 12 || five == 24 || five == 48 || five % 360 == 0)
            SaveLast(s, STATUS_SUCCESS, five * 5);
    }
    SaveLast(s, STATUS_SUCCESS, five * 5);
    k = RegOpen(REG_LIVE, REG_OPTION_VOLATILE);
    if (k) {
        RegPut(k, L"FullOn", 0);
        ZwClose(k);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* 60 times a second: the shown picture goes to the panel's memory, then Windows gets its beat */
static VOID Beat(PVOID Context)
{
    SCREEN *s = Context;
    RENDER *R = s->Render;
    EXT_SET_PARAMETERS sp;
    PEX_TIMER timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 1);
    if (timer) {
        ExInitializeSetTimerParameters(&sp);
        (VOID)ExSetTimer(timer, -VSYNC_100NS, VSYNC_100NS, &sp);
    }
    for (;;) {
        PVOID w[2];
        LARGE_INTEGER t;
        LONGLONG pa;
        UCHAR *from;
        NOTE n;

        w[0] = &R->Quit;
        w[1] = timer;
        t.QuadPart = -VSYNC_100NS;
        if (KeWaitForMultipleObjects(timer ? 2 : 1, w, WaitAny, Executive, KernelMode, FALSE, timer ? NULL : &t, NULL) ==
            STATUS_WAIT_0)
            break;
        pa = R->Primary;
        LockScreen(s);
        if (s->Active && s->Fb && s->Visible && pa != 0) {
            from = Seg(R, (ULONGLONG)pa, s->FbSize);
            /* the emulator's small checks also catch what Windows writes without a job: always there */
            if (from && (InterlockedExchange(&R->Dirty, 0) || !R->HasChip)) {
                if (!R->Chip.On || !ShowByChip(s, (ULONG)pa))
                    ShowByCpu(s, from);
            }
        }
        UnlockScreen(s);
        if (R->VsyncOn) {
            RtlZeroMemory(&n, sizeof(n));
            n.s = s;
            n.d.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            n.d.CrtcVsync.PhysicalAddress.QuadPart = pa;
            Notify(&n);
            R->Vsyncs++;
        }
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
    (VOID)InterlockedExchange64(&R->Primary, A->PrimaryAddress.QuadPart);
    (VOID)InterlockedExchange(&R->Dirty, 1);
    R->Flips++;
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
        a->Flags.CpuVisible = 1;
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

    UNREFERENCED_PARAMETER(Adapter);
    A->Width = p->Info.Width;
    A->Height = p->Info.Height;
    A->Format = (D3DDDIFORMAT)p->Info.Format;
    A->MultisampleMethod.NumSamples = 0;
    A->MultisampleMethod.NumQualityLevels = 0;
    A->RefreshRate.Numerator = 60;
    A->RefreshRate.Denominator = 1;
    A->PrivateDriverFormatAttribute = 0;
    A->Rotation = D3DDDI_ROTATION_IDENTITY;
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
    A->hContext = c;
    RtlZeroMemory(&A->ContextInfo, sizeof(A->ContextInfo));
    A->ContextInfo.DmaBufferSize = DMA_BYTES;
    A->ContextInfo.DmaBufferSegmentSet = 0;         /* contiguous ordinary memory */
    A->ContextInfo.DmaBufferPrivateDataSize = PRIV_BYTES;
    A->ContextInfo.AllocationListSize = 256;
    A->ContextInfo.PatchLocationListSize = 256;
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
    return o->Alloc->Info.Kind == T550_ALLOC_PRIMARY;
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
        (p->Pitch & 127) != 0 || (p->Offset & 255) != 0 || p->Offset + (ULONGLONG)p->Pitch * p->Height > o->Alloc->Info.Bytes)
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

static NTSTATUS APIENTRY RRender(const HANDLE Context, DXGKARG_RENDER *A)
{
    __declspec(align(8)) UCHAR cmd[sizeof(T550_CMD_COPY_DATA)];
    ULONG at = 0, n, left = A->DmaBufferPrivateDataSize, patches = A->PatchLocationListOutSize;
    UCHAR *priv = A->pDmaBufferPrivateData;

    UNREFERENCED_PARAMETER(Context);
    C_ASSERT(sizeof(T550_CMD_COPY_DATA) >= sizeof(T550_CMD_FILL_DATA));
    if (A->DmaSize < DMA_USED || (ULONGLONG)T550_CMDS_MAX * sizeof(OP) > PRIV_BYTES)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    while (at < A->CommandLength) {
        T550_CMD *h = (T550_CMD *)cmd;
        ULONG k;

        if (A->CommandLength - at < sizeof(T550_CMD))
            return STATUS_ILLEGAL_INSTRUCTION;
        __try {                         /* the program's memory: once into our own, then only that counts */
            n = min(A->CommandLength - at, (ULONG)sizeof(cmd));
            RtlCopyMemory(cmd, (const UCHAR *)A->pCommand + at, n);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_USER_BUFFER;
        }
        if (h->Size < sizeof(T550_CMD) || h->Size > n || (h->Size & 7) != 0)
            return STATUS_ILLEGAL_INSTRUCTION;
        if (left < sizeof(OP) || patches < 2)
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        if (!MakeOrder(A, cmd, h->Size, (OP *)priv))
            return STATUS_ILLEGAL_INSTRUCTION;
        for (k = ((OP *)priv)->Kind == OP_COPY ? 0 : 1; k < 2; k++) {
            RtlZeroMemory(A->pPatchLocationListOut, sizeof(*A->pPatchLocationListOut));
            A->pPatchLocationListOut->AllocationIndex = k == 0 ? ((OP *)priv)->Rect.SrcIndex : ((OP *)priv)->Rect.DstIndex;
            A->pPatchLocationListOut++;
            patches--;
        }
        priv += sizeof(OP);
        left -= sizeof(OP);
        at += h->Size;
    }
    A->pDmaBufferPrivateData = priv;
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

static NTSTATUS APIENTRY REscape(const HANDLE Adapter, const DXGKARG_ESCAPE *A)
{
    UNREFERENCED_PARAMETER(Adapter); UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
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
    s->Render = NULL;
    AdrenoStop(&R->Chip);
    KeFlushQueuedDpcs();                /* a late interrupt message may still be on its way (RDpc) */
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
        MmFreeContiguousMemorySpecifyCache(R->Mem, R->Size, MmWriteCombined);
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
    s->Render = R;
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
    }
    R->Mdl = IoAllocateMdl(NULL, CHUNK, FALSE, FALSE, NULL);
    R->MapVa = MmAllocateMappingAddress(CHUNK, R_TAG);
    if (!R->Mem || !R->Mdl || !R->MapVa) {
        RenderStop(s);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    R->ShownBytes = (ULONGLONG)s->Info.Pitch * s->Info.Height;
    if (IsTablet(s)) {
        R->HasChip = StartChip(R);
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
            RegPut(k, L"FullConfirmed", 0);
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
