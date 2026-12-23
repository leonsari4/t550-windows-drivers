/*
 * trial.c - small drawings before Windows may use the chip for drawing
 *
 * Every one uses programs from the real translator and goes the same way as a program's job: check, command list, chip.
 * The wanted pictures come from the simulated chip (tools: mktrial.py in the test folder). What went wrong is kept for
 * the report.
 */
#ifdef T550_ON_PC
#include "pc.h"
#else
#include "disp.h"
#endif
#include "draw.h"
#include "trial.h"
#include "trial_gen.h"
#include "../common/a3xx.h"

#define ITEMS_AT    0x0000              /* places in the memory for the trial */
#define TARGET_AT   0x18000
#define TEXTURE_AT  0x19000
#define PITCH       128
#define GUARD       0xFF406080u         /* what the target holds before; also right of the picture, where nothing may change */
#define TOLERANCE   4                   /* steps of 255: the chip calculates a little differently */

C_ASSERT(ARRAYSIZE(s_Trial) <= TRIAL_COUNT);

static ULONG Off(ULONG A, ULONG B)      /* the largest difference of the four parts */
{
    ULONG i, most = 0;

    for (i = 0; i < 32; i += 8) {
        const LONG d = (LONG)(A >> i & 255) - (LONG)(B >> i & 255);

        most = max(most, (ULONG)(d < 0 ? -d : d));
    }
    return most;
}

/* FALSE = the chip hangs, Out says at which one */
static BOOLEAN One(ULONG N, volatile UCHAR *Mem, ULONG Pa, ULONG *Words, TRIAL_RUN Run, PVOID Context, TRIAL_RESULT *Out)
{
    const T550_CMD_DRAW_DATA *d = (const T550_CMD_DRAW_DATA *)s_Trial[N].Draw;
    volatile ULONG           *target = (volatile ULONG *)(Mem + TARGET_AT), *tex = (volatile ULONG *)(Mem + TEXTURE_AT);
    DRAW_ITEM                 item[8];
    ULONG                     i, k, x, y, at = ITEMS_AT, n, place = Pa + TEXTURE_AT;

    RtlZeroMemory(item, sizeof(item));
    for (i = 0; i < s_Trial[N].Items && i < ARRAYSIZE(item); i++) {
        const ULONG    bytes = s_Trial[N].Item[i].Bytes;
        const ULONG   *from = s_Trial[N].Data + s_Trial[N].Item[i].At;
        volatile ULONG *to = (volatile ULONG *)(Mem + at);

        for (k = 0; k < (bytes + 3) / 4; k++)
            to[k] = from[k];
        item[i].Data = (const UCHAR *)from;
        item[i].Bytes = bytes;
        item[i].Pa = Pa + at;
        item[i].IsCode = s_Trial[N].Item[i].IsCode;
        if (item[i].IsCode && !DrawReadCode((const ULONGLONG *)from, bytes, s_Trial[N].Item[i].Pixel, &item[i].Code))
            return TRUE;                /* stays "not done" */
        at = (at + bytes + 511) & ~255u;
    }
    if (at > TARGET_AT || !DrawCheck(d, s_Trial[N].DrawBytes, item, s_Trial[N].Items))
        return TRUE;
    for (i = 0; i < PITCH / 4 * TRIAL_SIDE; i++)
        target[i] = GUARD;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            tex[y * PITCH / 4 + x] = s_TrialTex[y * 8 + x];
    n = DrawBegin(Words);
    n += DrawWords(Words + n, d, item, Pa + TARGET_AT, &place);
    if (!Run(Context, Words, n))
        return FALSE;
    Out->Done |= 1u << N;
    for (y = 0; y < TRIAL_SIDE; y++) {
        for (x = 0; x < PITCH / 4; x++) {
            const ULONG got = target[y * PITCH / 4 + x], want = x < TRIAL_SIDE ? s_Trial[N].Want[y * TRIAL_SIDE + x] : GUARD, off = Off(got, want);

            Out->Test[N].Most = (USHORT)max(Out->Test[N].Most, off);
            if (off > TOLERANCE && Out->Test[N].Wrong++ == 0) {
                Out->Test[N].Place = y << 16 | x;
                Out->Test[N].Got = got;
                Out->Test[N].Want = want;
            }
        }
    }
    if (Out->Test[N].Wrong > TRIAL_EDGE)
        Out->Bad |= 1u << N;
    return TRUE;
}

BOOLEAN DrawTrial(volatile UCHAR *Mem, ULONG Pa, ULONG *Words, TRIAL_RUN Run, PVOID Context, TRIAL_RESULT *Out)
{
    ULONG i;

    RtlZeroMemory(Out, sizeof(*Out));
    Out->Count = ARRAYSIZE(s_Trial);
    for (i = 0; i < ARRAYSIZE(s_Trial); i++) {
        if (!One(i, Mem, Pa, Words, Run, Context, Out)) {
            Out->Hang = i + 1;
            return FALSE;
        }
    }
    return Out->Bad == 0 && Out->Done == (1u << ARRAYSIZE(s_Trial)) - 1;
}

/* ---- depth and stencil ---- */

#define DW          100                 /* the picture; cut into several tiles */
#define DH          40
#define DPITCH      512
#define DZPITCH16   256
#define COLOR_AT    0x01000
#define DEPTH_AT    0x08000             /* 24 bits and stencil */
#define DEPTH16_AT  0x10000
#define D_LESS      (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(FUNC_LESS))
#define D_FUNC(f)   (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(f))
#define D_WRITE     A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE
#define S_ON(f, pass) (A3_RB_STENCIL_CONTROL_STENCIL_ENABLE | A3_RB_STENCIL_CONTROL_STENCIL_READ | A3_RB_STENCIL_CONTROL_FUNC(f) | A3_RB_STENCIL_CONTROL_ZPASS(pass))
#define S_REF(r)    (A3_RB_STENCILREFMASK_STENCILREF(r) | A3_RB_STENCILREFMASK_STENCILMASK(0xFF) | A3_RB_STENCILREFMASK_STENCILWRITEMASK(0xFF))

/* rectangles in one colour at one depth. Depth in quarters, so that the wanted picture needs no floating point */
static const struct { UCHAR Step, Color, Quarter, L, T, R, B; ULONG Depth, Stencil, Ref; } s_Rect[] = {
    {1, 7, 1, 0, 0, DW, DH,  D_FUNC(FUNC_NEVER) | D_WRITE, 0, 0},                                               /* nothing may change */
    {2, 1, 4, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS) | D_WRITE, S_ON(FUNC_ALWAYS, A3_STENCIL_REPLACE), S_REF(0)},   /* everything clear */
    {2, 4, 1, 5, 4, 60, 30,  D_LESS | D_WRITE, 0, 0},
    {2, 2, 2, 30, 10, 95, 36, D_LESS | D_WRITE, S_ON(FUNC_ALWAYS, A3_STENCIL_INCR_CLAMP), S_REF(0)},            /* behind the one before */
    {3, 6, 2, 0, 0, DW, 20,  D_FUNC(FUNC_LEQUAL), 0, 0},
    {3, 7, 3, 20, 0, 80, DH, D_FUNC(FUNC_ALWAYS), S_ON(FUNC_EQUAL, A3_STENCIL_KEEP), S_REF(1)},
    {3, 0, 1, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS), S_ON(FUNC_LESS, A3_STENCIL_KEEP), S_REF(9)},                  /* nowhere: 9 is not below it */
    {4, 3, 3, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS) | D_WRITE, 0, 0},
    {4, 5, 2, 0, 0, 40, DH,  D_FUNC(FUNC_GREATER) | D_WRITE, 0, 0},                                             /* nowhere */
    {4, 5, 2, 10, 5, 90, 35, D_LESS | D_WRITE, 0, 0},
    {4, 4, 3, 50, 0, DW, DH, D_LESS, 0, 0},                                                                     /* nowhere: as far as the first */
};
static UCHAR s_Color[DW * DH], s_Z[DW * DH], s_S[DW * DH];      /* the wanted picture */

static BOOLEAN Passes(ULONG F, ULONG A, ULONG B)
{
    return ((F & 1) && A < B) || ((F & 2) && A == B) || ((F & 4) && A > B);
}

static VOID Wanted(ULONG N)
{
    const ULONG dc = s_Rect[N].Depth, sc = s_Rect[N].Stencil, ref = s_Rect[N].Ref & 255;
    ULONG       x, y;

    for (y = s_Rect[N].T; y < s_Rect[N].B; y++) {
        for (x = s_Rect[N].L; x < s_Rect[N].R; x++) {
            const ULONG i = y * DW + x;

            if (sc && !Passes(sc >> 8 & 7, ref, s_S[i]))
                continue;
            if (!Passes(dc >> 4 & 7, s_Rect[N].Quarter, s_Z[i]))
                continue;
            if (sc) {
                const ULONG op = sc >> 14 & 7;

                s_S[i] = (UCHAR)(op == A3_STENCIL_REPLACE ? ref : op == A3_STENCIL_INCR_CLAMP ? s_S[i] + 1u : s_S[i]);
            }
            if (dc & D_WRITE)
                s_Z[i] = s_Rect[N].Quarter;
            s_Color[i] = s_Rect[N].Color;
        }
    }
}

static ULONG Word(ULONG Color)          /* bit 0 blue, 1 green, 2 red */
{
    return 0xFF000000 | (Color & 4 ? 0xFF0000 : 0) | (Color & 2 ? 0xFF00 : 0) | (Color & 1 ? 0xFF : 0);
}

static ULONG Pattern(ULONG I)
{
    return I * 0x9E3779B1u ^ 0x5A17C3E5u;
}

BOOLEAN DepthTrial(volatile UCHAR *Mem, ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, DEPTH_RESULT *Out)
{
    static const ULONG quarter[5] = {0, 0x3E800000, 0x3F000000, 0x3F400000, 0x3F800000};
    static const ULONG one = 0x3F800000;
    volatile ULONG    *color = (volatile ULONG *)(Mem + COLOR_AT), *depth = (volatile ULONG *)(Mem + DEPTH_AT);
    T550_CMD_DRAW_DATA d;
    DRAW_TILES         tiles;
    DRAW_ITEM          item[TILE_OWN + 1];
    ULONG              step, i, k, x, y, words, tile, n, pa[TILE_LISTS], len[TILE_LISTS];

    RtlZeroMemory(Out, sizeof(*Out));
    for (i = 0; i < DPITCH / 4 * DH; i++) {
        color[i] = Pattern(i);
        depth[i] = Pattern(i + 0x10000);
    }
    for (step = 1; step <= DEPTH_STEPS; step++) {
        const BOOLEAN deep = step < 4;
        BOOLEAN       first = TRUE;

        words = 0;
        for (i = 0; i < ARRAYSIZE(s_Rect); i++) {
            volatile ULONG *c = (volatile ULONG *)(Mem + 256 * i);

            if (s_Rect[i].Step != step)
                continue;
            DrawOwnJob(&d, DW, DH, 21, 2, 4, 4, Own);
            for (k = 0; k < TILE_OWN; k++)
                item[k] = Own[k];
            for (k = 0; k < 4; k++)     /* red, green, blue, alpha */
                c[k] = k == 3 || (s_Rect[i].Color >> (2 - k) & 1) ? one : 0;
            RtlZeroMemory(&item[TILE_OWN], sizeof(item[0]));
            item[TILE_OWN].Bytes = 16;
            item[TILE_OWN].Pa = Pa + 256 * i;
            d.PsConst = TILE_OWN;
            d.Color = 0;
            d.Pitch = DPITCH;
            d.Clip.Left = s_Rect[i].L;
            d.Clip.Top = s_Rect[i].T;
            d.Clip.Right = s_Rect[i].R;
            d.Clip.Bottom = s_Rect[i].B;
            d.View[4] = quarter[s_Rect[i].Quarter];     /* the corners have z = 0: all of the depth comes from here */
            d.View[5] = 0;
            d.ZFormat = deep ? 75 : 80;
            d.ZPitch = deep ? DPITCH : DZPITCH16;
            d.DepthControl = s_Rect[i].Depth;
            d.StencilControl = s_Rect[i].Stencil;
            d.StencilMask[0] = d.StencilMask[1] = s_Rect[i].Ref;
            if (first) {
                if (!DrawTilesFor(&tiles, &d, Pa + COLOR_AT, Pa + (deep ? DEPTH_AT : DEPTH16_AT), Own))
                    return FALSE;
                if (step != 3) {        /* small tiles, so that there are many; step 3 takes the usual size */
                    tiles.BinW = step == 4 ? 64 : 32;
                    tiles.BinH = 32;
                    tiles.ZBase = 0x4000;
                }
                words = DrawTilesHead((ULONG *)(Lists + TILE_LIST_DRAW), &tiles);
                first = FALSE;
            }
            words += DrawTilesJob((ULONG *)(Lists + TILE_LIST_DRAW) + words, &tiles, &d, item, NULL);
            if (step != 1)
                Wanted(i);
        }
        DrawTilesLists(Lists, ListsPa, &tiles, words, pa, len);
        tile = 0;
        while ((n = DrawTilesRing(Words, Room, &tiles, &tile, pa, len)) != 0) {
            if (!Run(Context, Words, n)) {
                Out->Hang = step;
                return FALSE;
            }
        }
        for (y = 0; y < DH; y++) {      /* also what lies between the lines */
            for (x = 0; x < DPITCH / 4; x++) {
                const ULONG at = y * DPITCH / 4 + x, got = color[at], want = step == 1 || x >= DW ? Pattern(at) : Word(s_Color[y * DW + x]), z = depth[at];

                if (got != want && Out->Wrong++ == 0) {
                    Out->Place = y << 16 | x;
                    Out->Got = got;
                    Out->Want = want;
                }
                if ((step == 1 || x >= DW) && z != Pattern(at + 0x10000) && Out->Wrong++ == 0) {
                    Out->Place = 0x80000000 | y << 16 | x;
                    Out->Got = z;
                    Out->Want = Pattern(at + 0x10000);
                }
            }
        }
        if (Out->Wrong != 0)
            return FALSE;
        Out->Good = step;
    }
    return TRUE;
}
