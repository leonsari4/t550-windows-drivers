/*
 * look.c - records what the desktop draws, on request (common/t550look.h).
 *
 * The desktop has several threads and devices. An entry's room is taken with one addition, so nobody waits for anybody; the
 * memory is only given back when nobody is inside (g_In).
 */
#define D3D_UMD_INTERFACE_VERSION D3D_UMD_INTERFACE_VERSION_WIN8
#include <windows.h>
#include <d3d9types.h>
#include <d3dumddi.h>
#include "../common/t550gpu.h"
#include "um.h"
#include "look.h"

static T550_LOOK *volatile g_Look;
static volatile LONG g_In, g_Turn, g_Number;
static UINT g_Bytes;                    /* as it was when the memory was found: the head may change */
#define KEYS 256
#ifdef UM_TRACE
#define TURNS 0
#else
#define TURNS 7                         /* every eighth picture: is there a request? */
#endif
static volatile LONG g_Key[KEYS];       /* programs that are in the record already */

static T550_LOOK *Enter(void)
{
    T550_LOOK *l;

    if (!g_Look)
        return NULL;
    InterlockedIncrement(&g_In);
    l = g_Look;
    if (l && l->State == T550_LOOK_RECORD)
        return l;
    InterlockedDecrement(&g_In);
    return NULL;
}

static VOID Leave(void)
{
    InterlockedDecrement(&g_In);
}

BOOL UmLooking(const UM_DEVICE *D)
{
    const T550_LOOK *l = g_Look;

    return l && D->Desk && l->State == T550_LOOK_RECORD;
}

static VOID Close(void)
{
    T550_LOOK *l = InterlockedExchangePointer((PVOID volatile *)&g_Look, NULL);
    UINT i;

    if (!l)
        return;
    Trace("look: closed\r\n");
    for (i = 0; i < 5000 && g_In != 0; i++)
        Sleep(1);
    if (g_In == 0)                      /* else it stays, that is better than a crash */
        UnmapViewOfFile(l);
}

static VOID Find(void)
{
    MEMORY_BASIC_INFORMATION m;
    HANDLE h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, T550_LOOK_NAME);
    T550_LOOK *l;
    UINT i;

    if (!h)
        return;
    l = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    CloseHandle(h);
    if (!l)
        return;
    if (VirtualQuery(l, &m, sizeof(m)) == 0 || m.RegionSize < sizeof(*l) || l->Magic != T550_LOOK_MAGIC || l->Version != T550_LOOK_VERSION || l->Bytes > m.RegionSize || l->Bytes < 0x10000 ||
        l->Bytes > 0x10000000 || l->State != T550_LOOK_RECORD) {
        UnmapViewOfFile(l);
        return;
    }
    g_Bytes = l->Bytes;
    for (i = 0; i < KEYS; i++)
        g_Key[i] = 0;
    InterlockedIncrement(&l->Opened);
    if (InterlockedCompareExchangePointer((PVOID volatile *)&g_Look, l, NULL))
        UnmapViewOfFile(l);
    Trace("look: found, %u bytes, state %ld\r\n", g_Bytes, l->State);
}

#ifdef UM_TRACE
VOID UmLookNow(void)
{
    if (!g_Look)
        Find();
}
#endif

/* room for one entry; its head is filled in. NULL = full. Only between Enter and Leave */
static PVOID Entry(T550_LOOK *L, const UM_DEVICE *D, UINT Kind, UINT Bytes, UINT Number)
{
    T550_LOOK_HEAD *h;
    LONG at;

    Bytes = (Bytes + 7) & ~7u;
    do {
        at = L->Used;
        if (at < (LONG)sizeof(*L) || (at & 7) != 0 || (UINT)at >= g_Bytes || Bytes > g_Bytes - (UINT)at) {
            InterlockedCompareExchange(&L->State, T550_LOOK_FULL, T550_LOOK_RECORD);
            return NULL;
        }
    } while (InterlockedCompareExchange(&L->Used, at + (LONG)Bytes, at) != at);
    h = (T550_LOOK_HEAD *)((UCHAR *)L + at);
    ZeroMemory(h, Bytes);
    h->Bytes = Bytes;
    h->Part = (UINT)L->Part;
    h->Frame = (UINT)L->Frame;
    h->Device = D->Stat.Devices;
    h->Number = Number;
    h->Kind = Kind;
    return h;
}

VOID UmLookPic(T550_LOOK_PIC *P, const UM_RESOURCE *R, UINT Sub)
{
    if (!R || Sub >= R->Count)
        return;
    P->Id = R->Alloc ? (UINT)R->Alloc : 1;
    P->Sub = Sub;
    P->Width = R->Surf[Sub].Width;
    P->Height = R->Surf[Sub].Height;
    P->Format = R->Format;
    P->Bits = R->Bits;
    P->Count = R->Count;
    P->Flags = (R->Far ? 1 : 0) | (R->Opened ? 2 : 0);
}

typedef struct _GRID {
    const T550_LOOK_PIXELS *P;
    UCHAR                  *To;
} GRID;

static VOID SeeGrid(PVOID Context, const UCHAR *Bits, const UM_SURFACE *S)
{
    const GRID *g = Context;
    const T550_LOOK_PIXELS *p = g->P;
    const LONG w = p->Rect[2] - p->Rect[0], h = p->Rect[3] - p->Rect[1];
    UCHAR *to = g->To;
    UINT x, y;

    for (y = 0; y < p->Down; y++) {
        const LONG v = p->Rect[1] + (LONG)((2 * y + 1) * (UINT)h / (2 * p->Down));

        for (x = 0; x < p->Across; x++, to += p->Unit) {
            const LONG u = p->Rect[0] + (LONG)((2 * x + 1) * (UINT)w / (2 * p->Across));

            if (u < (LONG)S->Width && v < (LONG)S->Rows)
                CopyMemory(to, Bits + (SIZE_T)v * S->Pitch + (SIZE_T)u * p->Unit, p->Unit);
        }
    }
}

/* pixels out of a part of a picture, as the chip leaves them after all the drawings so far. Rect NULL = all of it */
VOID UmLookGrid(UM_DEVICE *D, UINT Number, UINT What, UM_RESOURCE *R, UINT Sub, const T550_BOX *Rect, UINT Most)
{
    T550_LOOK_PIXELS *own;
    T550_LOOK *l;
    PVOID to;
    GRID g;
    UINT n;

    if (!R || Sub >= R->Count || !R->Alloc || R->Block != 1 || (R->Bits != 8 && R->Bits != 16 && R->Bits != 32 && R->Bits != 64) || R->Surf[Sub].Depth > 1)
        return;
    own = UmZero(sizeof(*own) + Most * Most * 8);       /* first into memory of our own: the look may take a while */
    if (!own)
        return;
    own->What = What;
    own->Id = (UINT)R->Alloc;
    own->Format = R->Format;
    own->Unit = R->Bits / 8;
    own->Rect[0] = Rect ? max(Rect->Left, 0) : 0;
    own->Rect[1] = Rect ? max(Rect->Top, 0) : 0;
    own->Rect[2] = min(Rect ? Rect->Right : 1 << 20, (LONG)R->Surf[Sub].Width);
    own->Rect[3] = min(Rect ? Rect->Bottom : 1 << 20, (LONG)R->Surf[Sub].Height);
    if (own->Rect[0] < own->Rect[2] && own->Rect[1] < own->Rect[3]) {
        own->Across = min((UINT)(own->Rect[2] - own->Rect[0]), Most);
        own->Down = min((UINT)(own->Rect[3] - own->Rect[1]), Most);
        g.P = own;
        g.To = (UCHAR *)(own + 1);
        if (!UmPeek(D, R, Sub, SeeGrid, &g))
            own->Across = own->Down = 0;        /* it could not be read: that is told, too */
        n = own->Across * own->Down * own->Unit;
        l = Enter();
        if (l) {
            to = Entry(l, D, T550_LOOK_GRID, (UINT)sizeof(*own) + n, Number);
            if (to)
                CopyMemory((UCHAR *)to + sizeof(own->Head), (UCHAR *)own + sizeof(own->Head), sizeof(*own) - sizeof(own->Head) + n);
            Leave();
        }
    }
    UmDrop(own);
}

/* the text of a program, once. Returns its key */
UINT UmLookCode(UM_DEVICE *D, const UM_SHADER *S)
{
    const UINT n = S && S->Tokens ? S->Bytes / 4 : 0;
    UINT key = 17, i;
    BOOL fresh = FALSE;
    T550_LOOK_CODE *c;
    T550_LOOK *l;

    if (n == 0)
        return 0;
    for (i = 0; i < n; i++)
        key = key * 31 + S->Tokens[i];
    if (key == 0)
        key = 1;
    for (i = 0; i < KEYS && g_Key[i] != (LONG)key; i++) {
        if (g_Key[i] == 0) {
            const LONG was = InterlockedCompareExchange(&g_Key[i], (LONG)key, 0);

            if (was == (LONG)key)
                return key;
            if (was == 0) {
                fresh = TRUE;
                break;
            }
        }
    }
    if (i < KEYS && !fresh)
        return key;                     /* it is there already */
    l = i < KEYS ? Enter() : NULL;
    if (l) {
        c = Entry(l, D, T550_LOOK_PROGRAM, (UINT)sizeof(*c) + n * 4, 0);
        if (c) {
            c->Key = key;
            c->Pixel = S->Pixel != 0;
            c->Words = n;
            c->Chip = S->Words;
            CopyMemory(c + 1, S->Tokens, (SIZE_T)n * 4);
        }
        Leave();
    }
    return key;
}

/* a finished entry of the caller; the head is filled in here */
VOID UmLookPut(UM_DEVICE *D, UINT Kind, UINT Number, const VOID *Data, UINT Bytes)
{
    T550_LOOK *l = Enter();

    if (l) {
        UCHAR *to = Entry(l, D, Kind, Bytes, Number);

        if (to)
            CopyMemory(to + sizeof(T550_LOOK_HEAD), (const UCHAR *)Data + sizeof(T550_LOOK_HEAD), Bytes - sizeof(T550_LOOK_HEAD));
        if (Kind == T550_LOOK_DRAW)
            InterlockedIncrement(&l->Draws);
        Leave();
    }
}

UINT UmLookNumber(void)
{
    return (UINT)InterlockedIncrement(&g_Number);
}

/* a copy or a fill, afterwards */
VOID UmLookMove(UM_DEVICE *D, UINT What, UM_RESOURCE *To, UINT ToSub, const RECT *ToRect, UM_RESOURCE *From, UINT FromSub, const RECT *FromRect, UINT Color, UINT Flags, HRESULT Result)
{
    const UINT n = UmLookNumber();
    T550_LOOK_MOVE m;
    T550_BOX b;

    ZeroMemory(&m, sizeof(m));
    m.What = What;
    m.Color = Color;
    m.Flags = Flags;
    m.Result = (UINT)Result;
    UmLookPic(&m.From, From, FromSub);
    UmLookPic(&m.To, To, ToSub);
    if (FromRect)
        CopyMemory(m.FromRect, FromRect, sizeof(m.FromRect));
    if (ToRect)
        CopyMemory(m.ToRect, ToRect, sizeof(m.ToRect));
    UmLookPut(D, T550_LOOK_COPY, n, &m, sizeof(m));
    if (To && ToRect && ToSub < To->Count) {
        CopyMemory(&b, ToRect, sizeof(b));
        UmLookGrid(D, n, T550_LOOK_AFTER, To, ToSub, &b, 32);
    }
}

/* a picture is shown: here a record begins and ends, never in the middle of one */
VOID UmLookShow(UM_DEVICE *D, const UM_RESOURCE *From, UINT Flags)
{
    T550_LOOK_SHOWN s;
    T550_LOOK *l;

    if (!D->Desk)
        return;
    if (!g_Look) {
        if ((InterlockedIncrement(&g_Turn) & TURNS) == 0)
            Find();
        return;
    }
    if (!UmLooking(D)) {
        Close();
        return;
    }
    ZeroMemory(&s, sizeof(s));
    UmLookPic(&s.From, From, 0);
    s.Flags = Flags;
    UmLookPut(D, T550_LOOK_SHOW, 0, &s, sizeof(s));
    UmLookGrid(D, 0, T550_LOOK_WHOLE, (UM_RESOURCE *)From, 0, NULL, 128);
    l = Enter();
    if (l) {
        InterlockedIncrement(&l->Frame);
        Leave();
    }
}
