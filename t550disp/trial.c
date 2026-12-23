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
C_ASSERT(TRIAL_JOB == sizeof(T550_CMD_DRAW_DATA) && TRIAL_TEXTURE == sizeof(T550_TEXTURE));      /* else: generate trial_gen.h again */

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
    n += DrawWords(Words + n, d, item, Pa + TARGET_AT, &place, NULL, 0);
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
#define STRAIGHT_AT 0x14000             /* the layers once more, not through the small memory */
#define D_LESS      (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(FUNC_LESS))
#define D_FUNC(f)   (A3_RB_DEPTH_CONTROL_Z_TEST_ENABLE | A3_RB_DEPTH_CONTROL_Z_READ_ENABLE | A3_RB_DEPTH_CONTROL_ZFUNC(f))
#define D_WRITE     A3_RB_DEPTH_CONTROL_Z_WRITE_ENABLE
#define S_ON(f, pass) (A3_RB_STENCIL_CONTROL_STENCIL_ENABLE | A3_RB_STENCIL_CONTROL_STENCIL_READ | A3_RB_STENCIL_CONTROL_FUNC(f) | A3_RB_STENCIL_CONTROL_ZPASS(pass))
#define S_REF(r)    (A3_RB_STENCILREFMASK_STENCILREF(r) | A3_RB_STENCILREFMASK_STENCILMASK(0xFF) | A3_RB_STENCILREFMASK_STENCILWRITEMASK(0xFF))

/* rectangles in one colour at one depth. Depth in quarters, so that the wanted picture needs no floating point */
static const struct { UCHAR Step, Color, Quarter, L, T, R, B; ULONG Depth, Stencil, Ref; } s_Rect[] = {
    {2, 7, 1, 0, 0, DW, DH,  D_FUNC(FUNC_NEVER) | D_WRITE, 0, 0},                                               /* nothing may change */
    {3, 1, 4, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS) | D_WRITE, S_ON(FUNC_ALWAYS, A3_STENCIL_REPLACE), S_REF(0)},   /* everything clear */
    {3, 4, 1, 5, 4, 60, 30,  D_LESS | D_WRITE, 0, 0},
    {3, 2, 2, 30, 10, 95, 36, D_LESS | D_WRITE, S_ON(FUNC_ALWAYS, A3_STENCIL_INCR_CLAMP), S_REF(0)},            /* behind the one before */
    {4, 6, 2, 0, 0, DW, 20,  D_FUNC(FUNC_LEQUAL), 0, 0},
    {4, 7, 3, 20, 0, 80, DH, D_FUNC(FUNC_ALWAYS), S_ON(FUNC_EQUAL, A3_STENCIL_KEEP), S_REF(1)},
    {4, 0, 1, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS), S_ON(FUNC_LESS, A3_STENCIL_KEEP), S_REF(9)},                  /* nowhere: 9 is not below it */
    {5, 3, 3, 0, 0, DW, DH,  D_FUNC(FUNC_ALWAYS) | D_WRITE, 0, 0},
    {5, 5, 2, 0, 0, 40, DH,  D_FUNC(FUNC_GREATER) | D_WRITE, 0, 0},                                             /* nowhere */
    {5, 5, 2, 10, 5, 90, 35, D_LESS | D_WRITE, 0, 0},
    {5, 4, 3, 50, 0, DW, DH, D_LESS, 0, 0},                                                                     /* nowhere: as far as the first */
};
static UCHAR s_Color[DW * DH], s_Z[DW * DH], s_S[DW * DH];      /* the wanted picture */
static TILE_JOB s_Job[TILE_JOBS];       /* only one trial or measurement runs at a time */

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

/* transparent as in Windows' desktop: the colours are multiplied with alpha already */
static VOID Glass(T550_CMD_DRAW_DATA *D)
{
    D->Blend |= A3_RB_MRT0_CONTROL_READ_DEST_ENABLE | A3_RB_MRT0_CONTROL_BLEND | A3_RB_MRT0_CONTROL_BLEND2;
    D->BlendControl |= A3_RB_MRT0_BLEND_CONTROL_RGB_DEST_FACTOR(FACTOR_ONE_MINUS_SRC_ALPHA) | A3_RB_MRT0_BLEND_CONTROL_ALPHA_DEST_FACTOR(FACTOR_ONE_MINUS_SRC_ALPHA);
}

/* sends all tiles; FALSE = the chip hangs */
static BOOLEAN AllTiles(UCHAR *Lists, ULONG ListsPa, DRAW_TILES *T, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context)
{
    ULONG tile = 0, n, pa[TILE_LISTS], len[TILE_LISTS];

    DrawTilesLists(Lists, ListsPa, T, pa, len);
    while ((n = DrawTilesRing(Words, Room, T, &tile, pa, len)) != 0) {
        if (!Run(Context, Words, n))
            return FALSE;
    }
    return TRUE;
}

/* transparent layers through the small memory have to give the same picture as straight into memory; that way was tried before (DrawTrial) */
static BOOLEAN LayerTrial(volatile UCHAR *Mem, ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, DEPTH_RESULT *Out)
{
    /* two pictures, one over the other: the first one everywhere, the second one only inside; in both some layers hide others */
    static const struct { UCHAR Round, Picture, Glass, L, T, R, B; } layer[] = {
        {0, 1, 1, 0, 0, DW, DH}, {0, 0, 1, 10, 3, 90, 33}, {0, 1, 0, 60, 0, DW, DH}, {0, 1, 1, 40, 0, 77, DH}, {0, 0, 1, 0, 20, DW, 21}, {0, 0, 0, 33, 33, 34, 34},
        {1, 0, 1, 11, 5, 91, 35}, {1, 0, 0, 11, 5, 91, 35}, {1, 1, 1, 20, 5, 70, 35},
    };
    static const ULONG tint[4] = {0x3E800000, 0x3F000000, 0, 0x3F000000};       /* 0.25, 0.5, 0, 0.5: half transparent */
    struct { T550_CMD_DRAW_DATA D; T550_TEXTURE T; } q;
    volatile ULONG *small = (volatile ULONG *)(Mem + COLOR_AT), *straight = (volatile ULONG *)(Mem + STRAIGHT_AT), *from = (volatile ULONG *)(Mem + DEPTH_AT), *c = (volatile ULONG *)Mem;
    const ULONG     texture = Pa + DEPTH_AT;
    DRAW_TILES      tiles;
    DRAW_ITEM       item[TILE_OWN + 1];
    ULONG           i, n = 0, round = ~0u;

    C_ASSERT(STRAIGHT_AT + DPITCH * DH <= DEPTH_BYTES && DEPTH16_AT + DZPITCH16 * DH <= STRAIGHT_AT);
    if (Room < DRAW_BEGIN_MAX + 6 * DRAW_WORDS_MAX)     /* most layers of a round */
        return FALSE;
    for (i = 0; i < DPITCH / 4 * DH; i++) {
        small[i] = straight[i] = Pattern(i);
        from[i] = Pattern(i + 0x20000);
    }
    for (i = 0; i < 4; i++)
        c[i] = tint[i];
    for (i = 0; i < TILE_OWN; i++)
        item[i] = Own[i];
    RtlZeroMemory(&item[TILE_OWN], sizeof(item[0]));
    item[TILE_OWN].Bytes = 16;
    item[TILE_OWN].Pa = Pa;
    for (i = 0; i < ARRAYSIZE(layer); i++) {
        const BOOLEAN first = layer[i].Round != round;

        round = layer[i].Round;
        if (layer[i].Picture) {
            DrawLayer(&q.D, &q.T, DW, DH, DPITCH, Own);
        } else {
            DrawOwnJob(&q.D, DW, DH, 21, 2, 4, 4, Own);
            q.D.PsConst = TILE_OWN;
            q.D.Color = 0;
            q.D.Pitch = DPITCH;
        }
        if (layer[i].Glass)
            Glass(&q.D);
        q.D.Clip.Left = layer[i].L;
        q.D.Clip.Top = layer[i].T;
        q.D.Clip.Right = layer[i].R;
        q.D.Clip.Bottom = layer[i].B;
        if (!layer[i].Glass)            /* its corners lie around the whole picture */
            q.D.Solid = q.D.Clip;
        if (first) {
            n = DrawBegin(Words);
            if (!DrawTilesFor(&tiles, &q.D, Pa + COLOR_AT, 0, FALSE, Own, s_Job))
                return FALSE;
            tiles.BinW = tiles.BinH = 32;       /* small ones, so that there are many */
            tiles.Trust = TRUE;
            DrawTilesHead((ULONG *)(Lists + TILE_LIST_DRAW), &tiles);
        }
        DrawTilesJob((ULONG *)(Lists + TILE_LIST_DRAW), &tiles, &q.D, item, &texture, 0);
        n += DrawWords(Words + n, &q.D, item, Pa + STRAIGHT_AT, &texture, NULL, 0);
        if (i + 1 < ARRAYSIZE(layer) && layer[i + 1].Round == round)
            continue;
        if (!Run(Context, Words, n) || !AllTiles(Lists, ListsPa, &tiles, Words, Room, Run, Context)) {
            Out->Hang = DEPTH_LAYERS;
            return FALSE;
        }
    }
    for (i = 0; i < DPITCH / 4 * DH; i++) {
        const ULONG got = small[i], want = straight[i];

        Out->Changed += want != Pattern(i);
        if (Off(got, want) > TOLERANCE && Out->Wrong++ == 0) {
            Out->Place = i / (DPITCH / 4) << 16 | i % (DPITCH / 4);
            Out->Got = got;
            Out->Want = want;
        }
    }
    return Out->Wrong == 0 && Out->Changed > DW * DH / 2;
}

BOOLEAN DepthTrial(volatile UCHAR *Mem, ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, DEPTH_RESULT *Out)
{
    static const ULONG quarter[5] = {0, 0x3E800000, 0x3F000000, 0x3F400000, 0x3F800000};
    static const ULONG one = 0x3F800000;
    volatile ULONG    *color = (volatile ULONG *)(Mem + COLOR_AT), *depth = (volatile ULONG *)(Mem + DEPTH_AT);
    T550_CMD_DRAW_DATA d;
    DRAW_TILES         tiles;
    DRAW_ITEM          item[TILE_OWN + 1];
    ULONG              step, i, k, x, y;

    RtlZeroMemory(Out, sizeof(*Out));
    if (!LayerTrial(Mem, Pa, Lists, ListsPa, Own, Words, Room, Run, Context, Out))
        return FALSE;
    Out->Good = DEPTH_LAYERS;
    for (i = 0; i < DPITCH / 4 * DH; i++) {
        color[i] = Pattern(i);
        depth[i] = Pattern(i + 0x10000);
    }
    for (step = 2; step <= DEPTH_STEPS; step++) {
        const BOOLEAN deep = step < 5;
        BOOLEAN       first = TRUE;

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
                if (!DrawTilesFor(&tiles, &d, Pa + COLOR_AT, Pa + (deep ? DEPTH_AT : DEPTH16_AT), TRUE, Own, s_Job))
                    return FALSE;
                if (step != 4) {        /* small tiles, so that there are many; step 4 takes the usual size */
                    tiles.BinW = step == 5 ? 64 : 32;
                    tiles.BinH = 32;
                    tiles.ZBase = 0x4000;
                }
                DrawTilesHead((ULONG *)(Lists + TILE_LIST_DRAW), &tiles);
                first = FALSE;
            }
            DrawTilesJob((ULONG *)(Lists + TILE_LIST_DRAW), &tiles, &d, item, NULL, 0);
            if (step != 2)
                Wanted(i);
        }
        if (!AllTiles(Lists, ListsPa, &tiles, Words, Room, Run, Context)) {
            Out->Hang = step;
            return FALSE;
        }
        for (y = 0; y < DH; y++) {      /* also what lies between the lines */
            for (x = 0; x < DPITCH / 4; x++) {
                const ULONG at = y * DPITCH / 4 + x, got = color[at], want = step == 2 || x >= DW ? Pattern(at) : Word(s_Color[y * DW + x]), z = depth[at];

                if (got != want && Out->Wrong++ == 0) {
                    Out->Place = y << 16 | x;
                    Out->Got = got;
                    Out->Want = want;
                }
                if ((step == 2 || x >= DW) && z != Pattern(at + 0x10000) && Out->Wrong++ == 0) {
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

/* ---- other formats, two pictures at once ---- */

#define FW          40
#define FH          8
#define FIRST_AT    0x01000
#define SECOND_AT   0x04000
#define TABLE_AT    0x05000             /* colours around textures: a multiple of its size */
#define PICTURE_AT  0x06000
#define CORNERS_AT  0x00100

BOOLEAN FormatTrial(volatile UCHAR *Mem, ULONG Pa, const DRAW_ITEM *Own, ULONG *Words, TRIAL_RUN Run, PVOID Context, FORMAT_RESULT *Out)
{
    static const ULONG colour[4] = {0x3E800000, 0x3F000000, 0x3F400000, 0x3F800000};       /* 0.25, 0.5, 0.75, 1 */
    static const struct { USHORT Format, Bytes; } step[FORMAT_STEPS] = {{36, 8}, {114, 4}, {115, 8}, {116, 16}, {21, 4}, {21, 4}};
    struct { T550_CMD_DRAW_DATA D; T550_TARGET O; } q;
    struct { T550_CMD_DRAW_DATA D; T550_TEXTURE T; } p;
    ULONG       table[DRAW_BORDER_BYTES / 4];
    const ULONG picture = Pa + PICTURE_AT;
    volatile ULONG *c = (volatile ULONG *)Mem;
    const ULONG second = Pa + SECOND_AT;
    DRAW_ITEM   item[TILE_OWN + 2];
    ULONG       i, k, n;

    C_ASSERT(sizeof(q) == sizeof(T550_CMD_DRAW_DATA) + sizeof(T550_TARGET));        /* it comes right behind the job */
    RtlZeroMemory(Out, sizeof(*Out));
    for (i = 0; i < 4; i++)
        c[i] = colour[i];
    for (i = 0; i < TILE_OWN; i++)
        item[i] = Own[i];
    RtlZeroMemory(&item[TILE_OWN], sizeof(item[0]));
    item[TILE_OWN].Bytes = 16;
    item[TILE_OWN].Pa = Pa;
    /* the corners of the whole picture once more; of the texture they ask for -0.5 to 1.5 */
    item[TILE_OWN + 1] = Own[4];
    item[TILE_OWN + 1].Pa = Pa + CORNERS_AT;
    for (k = 0; k < 4 * 8; k++) {
        const ULONG at = k % 8;

        ((volatile ULONG *)(Mem + CORNERS_AT))[k] = at < 2 ? ((k / 8) >> at & 1 ? 0x3F800000 : 0xBF800000) : at == 2 ? 0 : at == 3 ? 0x3F800000 :
                                                    at < 6 ? ((k / 8) >> (at - 4) & 1 ? 0x3FC00000 : 0xBF000000) : 0;
    }
    for (k = 0; k < T550_PITCH(FW * 4, 4) / 4 * FH; k++)
        ((volatile ULONG *)(Mem + PICTURE_AT))[k] = 0xFF20C060;
    for (i = 0; i < FORMAT_STEPS; i++) {
        const ULONG     pitch = T550_PITCH((ULONG)FW * step[i].Bytes, (ULONG)step[i].Bytes), at = pitch * (FH / 2) + FW / 2 * step[i].Bytes;
        volatile ULONG *first = (volatile ULONG *)(Mem + FIRST_AT + at), *other = (volatile ULONG *)(Mem + SECOND_AT + T550_PITCH(FW * 4, 4) * (FH / 2) + FW / 2 * 4);
        ULONG           good = 1;

        for (k = 0; k < (SECOND_AT - FIRST_AT) / 4; k++)
            ((volatile ULONG *)(Mem + FIRST_AT))[k] = GUARD;
        *other = GUARD;
        DrawOwnJob(&q.D, FW, FH, step[i].Format, 2, 4, 4, Own);
        q.D.PsConst = TILE_OWN;
        q.D.Color = 0;
        q.D.Pitch = pitch;
        if (i == 4) {                   /* the same colour once more, as one floating point number */
            q.D.More = 1;
            RtlZeroMemory(&q.O, sizeof(q.O));
            q.O.Format = 114;
            q.O.Pitch = T550_PITCH(FW * 4, 4);
            q.O.Blend = A3_RB_MRT0_CONTROL_COMPONENT_ENABLE(15);
        }
        n = DrawBegin(Words);
        if (i == 5) {                   /* a quarter of the width on each side lies outside of the texture */
            DrawLayer(&p.D, &p.T, FW, FH, pitch, Own);
            p.D.Stream[0].Item = p.D.Stream[1].Item = TILE_OWN + 1;
            p.T.Samp0 = A3_TEX_SAMP0_WRAP_S(A3XX_TEX_CLAMP_TO_BORDER) | A3_TEX_SAMP0_WRAP_T(A3XX_TEX_CLAMP_TO_BORDER) | A3_TEX_SAMP0_WRAP_R(A3XX_TEX_CLAMP_TO_BORDER);
            p.T.Border = 0x80FF4000;
            (VOID)DrawBorders(&p.D, table);
            for (k = 0; k < DRAW_BORDER_BYTES / 4; k++)
                ((volatile ULONG *)(Mem + TABLE_AT))[k] = table[k];
            n += DrawWords(Words + n, &p.D, item, Pa + FIRST_AT, &picture, NULL, Pa + TABLE_AT);
        } else {
            n += DrawWords(Words + n, &q.D, item, Pa + FIRST_AT, NULL, &second, 0);
        }
        if (!Run(Context, Words, n)) {
            Out->Hang = i + 1;
            return FALSE;
        }
        for (k = 0; k < step[i].Bytes / 4u; k++)
            Out->Got[i][k] = first[k];
        if (i == 4) {
            Out->Got[i][1] = *other;
            good = Off(Out->Got[i][0], 0xFF4080BF) <= TOLERANCE && Out->Got[i][1] == colour[0];
        } else if (i == 5) {
            Out->Got[i][1] = *(volatile ULONG *)(Mem + FIRST_AT);   /* the corner */
            good = Off(Out->Got[i][0], 0xFF20C060) <= TOLERANCE && Off(Out->Got[i][1], 0x80FF4000) <= TOLERANCE;
        } else if (i == 0) {            /* two numbers of 16 bits in each word: the upper halves decide */
            good = Off(Out->Got[i][0] >> 8 & 0x00FF00FF, 0x00800040) <= 1 && Off(Out->Got[i][1] >> 8 & 0x00FF00FF, 0x00FF00BF) <= 1;
        } else {
            for (k = 0; k < step[i].Bytes / 4u; k++)
                good &= Out->Got[i][k] == colour[k];
        }
        Out->Done |= 1u << i;
        Out->Good |= good << i;
    }
    return TRUE;
}

/* ---- what drawing costs ---- */

#define LAYERS  8
#define SMALLS  32                      /* jobs of one pixel */
#define KINDS   6

static ULONG Us(BENCH_CLOCK Clock, ULONGLONG T0)
{
    const ULONGLONG us = Clock() - T0;

    return us > 1000000 ? 1000000 : (ULONG)us;
}

BOOLEAN DrawBench(ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, BENCH_CLOCK Clock, DRAW_COST *Cost)
{
    struct { T550_CMD_DRAW_DATA D; T550_TEXTURE T; } q;
    const ULONG texture = Pa + BENCH_BYTES / 2;
    DRAW_TILES  tiles;
    ULONG       best[KINDS] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u}, round, kind, i, n, layer;

    C_ASSERT(BENCH_W * BENCH_H * 4 <= BENCH_BYTES / 2);
    if (Room < DRAW_BEGIN_MAX + LAYERS * DRAW_WORDS_MAX)
        return FALSE;
    for (round = 0; round < 3; round++) {
        /* straight: without, with transparency; tiles: 1 layer, 1 + LAYERS layers, 1 layer + SMALLS tiny jobs, 1 layer that hides everything */
        for (kind = 0; kind < KINDS; kind++) {
            const ULONG layers = kind < 2 ? LAYERS : kind == 2 || kind == 5 ? 1 : 1 + (kind == 3 ? LAYERS : SMALLS);
            ULONGLONG   t0;

            DrawLayer(&q.D, &q.T, BENCH_W, BENCH_H, BENCH_W * 4, Own);
            if (kind == 5)
                q.D.Solid = q.D.Clip;
            else if (kind != 0)
                Glass(&q.D);
            if (kind < 2) {
                n = DrawBegin(Words);
                for (i = 0; i < layers; i++)
                    n += DrawWords(Words + n, &q.D, Own, Pa, &texture, NULL, 0);
                t0 = Clock();
                if (!Run(Context, Words, n))
                    return FALSE;
                best[kind] = min(best[kind], Us(Clock, t0));
                continue;
            }
            if (!DrawTilesFor(&tiles, &q.D, Pa, 0, FALSE, Own, s_Job))
                return FALSE;
            tiles.Trust = TRUE;         /* only our own numbers are in there now */
            DrawTilesHead((ULONG *)(Lists + TILE_LIST_DRAW), &tiles);
            for (i = 0; i < layers; i++) {
                if (kind == 4 && i == 1)
                    q.D.Clip.Right = q.D.Clip.Bottom = 1;
                DrawTilesJob((ULONG *)(Lists + TILE_LIST_DRAW), &tiles, &q.D, Own, &texture, 0);
            }
            t0 = Clock();
            if (!AllTiles(Lists, ListsPa, &tiles, Words, Room, Run, Context))
                return FALSE;
            best[kind] = min(best[kind], Us(Clock, t0));
            if (tiles.Drawn != 1 || tiles.Unloaded != (kind == 5 ? 1u : 0u))
                return FALSE;
        }
    }
    for (i = 0; i < KINDS; i++) {
        if (best[i] == 0 || best[i] >= 100000)
            return FALSE;
    }
    if (best[3] <= best[2] || best[4] < best[2])
        return FALSE;
    Cost->Opaque = best[0] * 1000 / (LAYERS * BENCH_K);
    Cost->Blend = best[1] * 1000 / (LAYERS * BENCH_K);
    Cost->Layer = (best[3] - best[2]) * 1000 / (LAYERS * BENCH_K);
    Cost->Job = (best[4] - best[2]) * 1000 / SMALLS;
    layer = Cost->Layer * BENCH_K;
    Cost->Tile = best[2] * 1000 > layer + 1000 ? best[2] * 1000 - layer : 1000;
    Cost->Load = min(best[2] > best[5] ? (best[2] - best[5]) * 1000 : 0, Cost->Tile);
    Cost->Measured++;
    return TRUE;
}
