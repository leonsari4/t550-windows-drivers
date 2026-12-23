/*
 * sm1.c - rewrites programs of shader model 1 (corners 1.0 and 1.1, pixels 1.1 to 1.4) as shader model 2 (see sm2.h)
 *
 * Old pixel programs work differently: the texture registers t# hold coordinates first and colours later, sources and
 * results can be scaled on the way, and two instructions can run side by side.  All of that becomes plain
 * instructions of model 2; the translator (sm2.c) then drops what turns out to be needless.
 */
#include "sm2.h"

typedef unsigned int U32;

/* kinds of registers, D3DSPR_* */
enum { TEMP = 0, INPUT = 1, CONSTANT = 2, TEXTURE = 3, SAMPLER = 10, COLOR = 8 };
#define TYPE(tok)   (((tok) >> 28 & 7) | ((tok) >> 8 & 0x18))
#define INDEX(tok)  ((tok) & 0x7FF)
#define REG(t, n)   (0x80000000u | (U32)(t) << 28 | (n))        /* types up to 7 */
#define XYZW        0xE40000u           /* swizzle: each component itself */
#define MASK(m)     ((U32)(m) << 16)
#define ALL         MASK(15)
#define SAT         0x100000u
#define NEG         0x1000000u
#define ONLY(c)     ((c) * 0x550000u)   /* swizzle: component c four times */

/* registers of the new program that the old one cannot know */
#define TX(n)       (8 + (n))           /* temporary: what an old program calls t# after it was loaded */
#define PAIR        16                  /* results of two instructions side by side: 16, 17 */
#define WORK        18                  /* 18..25: sources, results before they are scaled */
#define ROWS        26                  /* u, v, w of the matrix instructions */
#define FIXED       200                 /* constants: fixed numbers */

typedef struct _UP {
    const U32 *T;
    U32        Words, *Out, N, Max;
    U32        Version;                 /* minor number of pixel programs, 0 = corners */
    U32        Work;                    /* next free WORK register */
    U32        Divide;                  /* SH_STATE.Divide, without cube textures */
    int        Err;
} UP;

static void W(UP *u, U32 Word)
{
    if (u->N < u->Max)
        u->Out[u->N++] = Word;
    else
        u->Err = SH_BIG;
}

static void Op1(UP *u, U32 Op, U32 D, U32 A)
{
    W(u, Op | 2u << 24);
    W(u, D);
    W(u, A);
}

static void Op2(UP *u, U32 Op, U32 D, U32 A, U32 B)
{
    W(u, Op | 3u << 24);
    W(u, D);
    W(u, A);
    W(u, B);
}

static void Op3(UP *u, U32 Op, U32 D, U32 A, U32 B, U32 C)
{
    W(u, Op | 4u << 24);
    W(u, D);
    W(u, A);
    W(u, B);
    W(u, C);
}

enum { MOV = 1, ADD = 2, SGE = 13, MAD = 4, MUL = 5, RCP = 6, DP3 = 8, FRC = 19, MOVA = 46, EXP = 14, LOG = 15, DCL = 31, KILL = 65, TEXLD = 66, DEF = 81, CMP = 88, DP2ADD = 90 };

/* fixed numbers: def c200..c203 at the start of every new pixel program */
static const float g_Fixed[4][4] = {{0.0f, 1.0f, 0.5f, -0.5f}, {2.0f, -1.0f, 4.0f, 8.0f}, {0.25f, 0.125f, -2.0f, 1.0f / 3.0f}, {1e-20f, 0.0f, 0.0f, 0.0f}};
#define K(row, c)   (REG(CONSTANT, FIXED + (row)) | ONLY(c))
#define ZERO        K(0, 0)
#define ONE         K(0, 1)
#define HALF        K(0, 2)
#define MHALF       K(0, 3)
#define TWO         K(1, 0)
#define MONE        K(1, 1)

static void Fixed(UP *u)
{
    union { float F; U32 U; } v;
    U32 i, k;

    for (i = 0; i < 4; i++) {
        W(u, DEF | 5u << 24);
        W(u, REG(CONSTANT, FIXED + i) | ALL);
        for (k = 0; k < 4; k++) {
            v.F = g_Fixed[i][k];
            W(u, v.U);
        }
    }
}

/* words after the one that names the instruction; versions before 2 do not say it themselves */
static int Follow(U32 Op, U32 Version)
{
    static const signed char n[] = {
        [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3, [12] = 3, [13] = 3, [14] = 2, [15] = 2,
        [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3, [23] = 3, [24] = 3, [31] = 2, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2,
        [69] = 2, [70] = 2, [71] = 2, [72] = 2, [73] = 2, [74] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2, [84] = 2,
        [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
    };

    if (Op == 0xFFFD)
        return 0;                       /* phase */
    if (Version == 4 && (Op == 64 || Op == 66))
        return 2;                       /* texcrd, texld name their coordinates */
    if (Op >= sizeof(n) || (Op != 0 && n[Op] == 0))
        return -1;
    return n[Op];
}

/* what a source of an old pixel program is called now, without swizzle and modifier */
static U32 Name(UP *u, U32 Tok)
{
    const U32 t = TYPE(Tok), n = INDEX(Tok);

    if (t == TEMP && n < 6)
        return REG(TEMP, n);
    if (t == INPUT && n < 2)
        return REG(INPUT, n);
    if (t == CONSTANT && n < 8)
        return REG(CONSTANT, n);
    if (t == TEXTURE && n < 6)          /* 1.4 reads coordinates only with texld and texcrd */
        return u->Version == 4 ? REG(TEXTURE, n) : REG(TEMP, TX(n));
    u->Err = SH_BAD;
    return REG(TEMP, 0);
}

/* the source with its scaling worked out */
static U32 Read(UP *u, U32 Tok)
{
    const U32 mod = Tok >> 24 & 15, sw = Tok & 0xFF0000, r = Name(u, Tok);
    U32 w;

    if (mod == 0)
        return r | sw;
    if (mod == 1)
        return r | sw | NEG;
    w = REG(TEMP, WORK + u->Work++);
    switch (mod) {
    case 2: case 3:                     /* _bias, and negative */
        Op2(u, ADD, w | ALL, r | sw, MHALF);
        break;
    case 4: case 5:                     /* _bx2 */
        Op3(u, MAD, w | ALL, r | sw, TWO, MONE);
        break;
    case 6:                             /* 1 - x */
        Op2(u, ADD, w | ALL, ONE, r | sw | NEG);
        break;
    case 7: case 8:                     /* _x2 */
        Op2(u, ADD, w | ALL, r | sw, r | sw);
        break;
    default:
        u->Err = SH_BAD;
        break;
    }
    return w | XYZW | (mod == 3 || mod == 5 || mod == 8 ? NEG : 0);
}

/* coordinates of texture stage N as they come from the corners */
static U32 Coord(UP *u, U32 N)
{
    if (N >= 8)
        u->Err = SH_BAD;
    return REG(TEXTURE, N) | XYZW;
}

/* colour of stage N at coordinates A into temporary D */
static void Sample(UP *u, U32 D, U32 A, U32 N, U32 Divide)
{
    if (N >= 6)
        u->Err = SH_BAD;
    W(u, TEXLD | 3u << 24 | (Divide ? 1u << 16 : 0));
    W(u, REG(TEMP, D) | ALL);
    W(u, A);
    W(u, 0x80000000u | 2u << 28 | 1u << 11 | XYZW | N);        /* s# */
}

/* component C of a source, four times */
static U32 Pick(U32 Tok, U32 C)
{
    return (Tok & ~0xFF0000u) | ONLY(Tok >> (16 + 2 * C) & 3);
}

/* the first two numbers of B times the bump matrix of stage N (constants SH_BUMP), plus A, into D.xy */
static void Bump(UP *u, U32 D, U32 A, U32 B, U32 N)
{
    const U32 m = REG(CONSTANT, SH_BUMP + 2 * N);

    if (N >= 6)
        u->Err = SH_BAD;
    /* x: 00 and 10, y: 01 and 11; the constant holds them as 00, 01, 10, 11 */
    Op3(u, MAD, REG(TEMP, D) | MASK(3), Pick(B, 0), m | 0x040000u, A);          /* .xyxx */
    Op3(u, MAD, REG(TEMP, D) | MASK(3), Pick(B, 1), m | 0x0E0000u, REG(TEMP, D) | XYZW);        /* .zwxx */
}

/* one instruction of an old pixel program. Side: 1 or 2 = one of two that run side by side, the result goes to PAIR first */
static void Pixel(UP *u, U32 At, U32 Op, U32 Side)
{
    const U32 *t = &u->T[At + 1], d = t[0], n = INDEX(d), mask = d & 0xF0000;
    U32 a, b, c, s, shift, to;

    u->Work = 0;
    switch (Op) {
    case 0: case 0xFFFD: case 31: case 81:
        return;
    case 64:                            /* texcoord, texcrd */
        if (u->Version != 4) {
            Op1(u, MOV, REG(TEMP, TX(n)) | MASK(7) | SAT, Coord(u, n));
            Op1(u, MOV, REG(TEMP, TX(n)) | MASK(8), ONE);
            return;
        }
        /* fall through */
    case 66:                            /* tex, texld */
        if (u->Version != 4) {
            Sample(u, TX(n), Coord(u, n), n, u->Divide >> n & 1);
            return;
        }
        a = t[1];
        s = a >> 24 & 15;               /* _dz, _dw: divided by the third number (that is w if the swizzle says so) */
        b = Name(u, a) | (a & 0xFF0000);
        if (n >= 6 || (s != 0 && s != 9 && s != 10)) {
            u->Err = SH_BAD;
            return;
        }
        if (s != 0) {
            const U32 w = REG(TEMP, WORK);

            Op1(u, RCP, w | MASK(8), (b & ~0xFF0000u) | ONLY(a >> 20 & 3));
            Op2(u, MUL, w | MASK(7), b, w | ONLY(3));
            b = w | XYZW;
        }
        if (Op == 64) {
            Op1(u, MOV, REG(TEMP, n) | mask, b);
        } else {
            Sample(u, n, b, n, 0);
        }
        return;
    case KILL:
        if (TYPE(d) == TEXTURE)
            W(u, KILL | 1u << 24), W(u, REG(TEXTURE, n) | MASK(7));
        else
            W(u, KILL | 1u << 24), W(u, REG(TEMP, n) | MASK(7));
        return;
    case 67: case 68:                   /* texbem, texbeml */
        a = Coord(u, n);
        if (u->Divide >> n & 1) {       /* what the bumps add is not divided */
            const U32 w = REG(TEMP, WORK + 1);

            Op1(u, RCP, w | MASK(8), (a & ~0xFF0000u) | ONLY(3));
            Op2(u, MUL, w | MASK(3), a, w | ONLY(3));
            a = w | XYZW;
        }
        Bump(u, WORK, a, Name(u, t[1]) | XYZW, n);
        Op1(u, MOV, REG(TEMP, WORK) | MASK(4), ZERO);           /* only a cube would look at it */
        Sample(u, TX(n), REG(TEMP, WORK) | XYZW, n, 0);
        if (Op == 68) {                 /* and brighter or darker by the third number */
            const U32 l = REG(CONSTANT, SH_BUMP + 2 * n + 1);

            Op3(u, MAD, REG(TEMP, WORK) | MASK(8) | SAT, (Name(u, t[1]) & ~0xFF0000u) | ONLY(2), l | ONLY(0), l | ONLY(1));
            Op2(u, MUL, REG(TEMP, TX(n)) | MASK(7), REG(TEMP, TX(n)) | XYZW, REG(TEMP, WORK) | ONLY(3));
        }
        return;
    case 69: case 70: case 82:          /* texreg2ar, texreg2gb, texreg2rgb */
        a = Read(u, t[1]);
        a = (a & ~0xFF0000u) | (Op == 69 ? 0x030000u : Op == 70 ? 0x090000u : 0x240000u);
        Op1(u, MOV, REG(TEMP, WORK + 1) | MASK(7), a);
        Sample(u, TX(n), REG(TEMP, WORK + 1) | XYZW, n, 0);
        return;
    case 71: case 73:                   /* texm3x2pad, texm3x3pad: one row; the last instruction uses them */
        a = Read(u, t[1]);
        Op2(u, DP3, REG(TEMP, ROWS) | MASK(8), Coord(u, n), a);
        /* rows move up: x <- y <- new */
        Op1(u, MOV, REG(TEMP, ROWS) | MASK(1), REG(TEMP, ROWS) | ONLY(1));
        Op1(u, MOV, REG(TEMP, ROWS) | MASK(2), REG(TEMP, ROWS) | ONLY(3));
        return;
    case 72: case 74: case 76: case 77: case 86: {      /* texm3x2tex, texm3x3tex, texm3x3spec, texm3x3vspec, texm3x3 */
        const U32 r = REG(TEMP, ROWS);

        a = Read(u, t[1]);
        if (Op == 72) {                 /* u is in y (one row before this one) */
            Op2(u, DP3, r | MASK(8), Coord(u, n), a);
            Op1(u, MOV, r | MASK(1), r | ONLY(1));
            Op1(u, MOV, r | MASK(2), r | ONLY(3));
            Op1(u, MOV, r | MASK(4), ZERO);
            Sample(u, TX(n), r | XYZW, n, 0);
            return;
        }
        Op2(u, DP3, r | MASK(4), Coord(u, n), a);
        if (Op == 86) {
            Op1(u, MOV, REG(TEMP, TX(n)) | MASK(7), r | XYZW);
            Op1(u, MOV, REG(TEMP, TX(n)) | MASK(8), ONE);
            return;
        }
        if (Op != 74) {                 /* mirrored: 2 * (N.E) / (N.N) * N - E */
            const U32 e = REG(TEMP, WORK + 1), q = REG(TEMP, WORK + 2);

            if (Op == 76) {
                Op1(u, MOV, e | MASK(7), Name(u, t[2]) | XYZW);
            } else {                    /* the eye is in the fourth coordinates of the three stages */
                if (n < 2) {
                    u->Err = SH_BAD;
                    return;
                }
                Op1(u, MOV, e | MASK(1), REG(TEXTURE, n - 2) | ONLY(3));
                Op1(u, MOV, e | MASK(2), REG(TEXTURE, n - 1) | ONLY(3));
                Op1(u, MOV, e | MASK(4), REG(TEXTURE, n) | ONLY(3));
            }
            Op2(u, DP3, q | MASK(1), r | XYZW, e | XYZW);
            Op2(u, DP3, q | MASK(2), r | XYZW, r | XYZW);
            Op1(u, RCP, q | MASK(2), q | ONLY(1));
            Op2(u, MUL, q | MASK(1), q | ONLY(0), q | ONLY(1));
            Op2(u, ADD, q | MASK(1), q | ONLY(0), q | ONLY(0));
            Op3(u, MAD, REG(TEMP, WORK + 3) | MASK(7), q | ONLY(0), r | XYZW, e | XYZW | NEG);
            Sample(u, TX(n), REG(TEMP, WORK + 3) | XYZW, n, 0);
            return;
        }
        Sample(u, TX(n), r | XYZW, n, 0);
        return;
    }
    case 83:                            /* texdp3tex: along one line of the picture */
        a = Read(u, t[1]);
        Op1(u, MOV, REG(TEMP, WORK + 1) | MASK(15), ZERO);
        Op2(u, DP3, REG(TEMP, WORK + 1) | MASK(1), Coord(u, n), a);
        Sample(u, TX(n), REG(TEMP, WORK + 1) | XYZW, n, 0);
        return;
    case 85:                            /* texdp3 */
        a = Read(u, t[1]);
        Op2(u, DP3, REG(TEMP, TX(n)) | ALL, Coord(u, n), a);
        return;
    case 84: case 87:                   /* own depth: not yet */
        u->Err = SH_LATER;
        return;
    default:
        break;
    }
    /* arithmetic: target, then the sources */
    if (!((TYPE(d) == TEMP && n < 6) || (TYPE(d) == TEXTURE && u->Version != 4 && n < 4))) {
        u->Err = SH_BAD;
        return;
    }
    shift = d >> 24 & 15;
    to = Side ? REG(TEMP, PAIR + Side - 1) : TYPE(d) == TEMP ? REG(TEMP, n) : REG(TEMP, TX(n));
    s = shift ? REG(TEMP, WORK + 7) : to;
    c = shift ? 0 : d & SAT;
    switch (Op) {
    case 1:
        a = Read(u, t[1]);
        Op1(u, MOV, s | mask | c, a);
        break;
    case 2: case 3: case 5: case 8: case 9:
        a = Read(u, t[1]);
        b = Read(u, t[2]);
        Op2(u, Op, s | mask | c, a, b);
        break;
    case 4: case 18: case 88:           /* mad, lrp, cmp */
        a = Read(u, t[1]);
        b = Read(u, t[2]);
        Op3(u, Op, s | mask | c, a, b, Read(u, t[3]));
        break;
    case 80: {                          /* cnd: above one half? */
        U32 x;

        a = Read(u, t[1]);
        b = Read(u, t[2]);
        x = Read(u, t[3]);
        Op2(u, ADD, REG(TEMP, WORK + 6) | ALL, HALF, a ^ NEG);
        Op3(u, CMP, s | mask | c, REG(TEMP, WORK + 6) | XYZW, x, b);
        break;
    }
    case 89:                            /* bem */
        a = Read(u, t[1]);
        b = Read(u, t[2]);
        Bump(u, WORK + 6, a, b, n);
        Op1(u, MOV, s | mask | c, REG(TEMP, WORK + 6) | XYZW);
        break;
    default:
        u->Err = SH_BAD;
        return;
    }
    if (shift) {
        const U32 k = shift == 1 ? TWO : shift == 2 ? K(1, 2) : shift == 3 ? K(1, 3) : shift == 15 ? HALF : shift == 14 ? K(2, 0) : shift == 13 ? K(2, 1) : 0;

        if (k == 0)
            u->Err = SH_BAD;
        Op2(u, MUL, to | mask | (d & SAT), s | XYZW, k);
    }
}

/* the target of an arithmetic instruction under its new name */
static U32 Target(U32 Tok)
{
    return TYPE(Tok) == TEXTURE ? REG(TEMP, TX(INDEX(Tok))) : REG(TEMP, INDEX(Tok));
}

static int IsArithmetic(U32 Op)
{
    return (Op >= 1 && Op <= 18) || Op == 80 || Op == 88 || Op == 89;
}

static int UpgradePixel(UP *u, const SH_STATE *S)
{
    U32 at, used = 0, colors = 0, k;

    /* which coordinates and textures are there? */
    for (at = 1; at < u->Words && u->T[at] != 0xFFFF;) {
        const U32 op = u->T[at] & 0xFFFF;
        const int len = op == 0xFFFE ? (int)(u->T[at] >> 16 & 0x7FFF) : Follow(op, u->Version);

        if (len < 0 || at + (U32)len >= u->Words)
            return SH_BAD;
        if (op != 0xFFFE && op != 81) {
            for (k = 1; k <= (U32)len; k++) {
                const U32 t = u->T[at + k];

                if (TYPE(t) == TEXTURE && INDEX(t) < 6 && (u->Version == 4 || k == 1))
                    used |= 1u << INDEX(t);
                if (TYPE(t) == INPUT && INDEX(t) < 2)
                    colors |= 1u << INDEX(t);
            }
            if (op == 77 && INDEX(u->T[at + 1]) >= 2)   /* texm3x3vspec reads the two stages before it, too */
                used |= 3u << (INDEX(u->T[at + 1]) - 2);
        }
        at += 1 + (U32)len;
    }
    if (at >= u->Words)
        return SH_BAD;
    W(u, 0xFFFF0200u);
    Fixed(u);
    for (at = 1; u->T[at] != 0xFFFF;) {         /* the program's own numbers */
        const U32 op = u->T[at] & 0xFFFF;
        const U32 len = op == 0xFFFE ? u->T[at] >> 16 & 0x7FFF : (U32)Follow(op, u->Version);

        if (op == 81) {
            W(u, DEF | 5u << 24);
            for (k = 1; k <= 5; k++)
                W(u, u->T[at + k]);
        }
        at += 1 + len;
    }
    for (k = 0; k < 6; k++) {
        if (used >> k & 1) {
            W(u, DCL | 2u << 24);
            W(u, 0x80000000u);
            W(u, REG(TEXTURE, k) | ALL);
        }
        if (k < 2 && (colors >> k & 1)) {
            W(u, DCL | 2u << 24);
            W(u, 0x80000000u);
            W(u, REG(INPUT, k) | ALL);
        }
        W(u, DCL | 2u << 24);           /* what kind of texture it is shows only when something is set */
        W(u, 0x80000000u | (S && (S->Cube >> k & 1) ? 3u : 2u) << 27);
        W(u, 0x80000000u | 2u << 28 | 1u << 11 | ALL | k);
    }
    for (at = 1; u->T[at] != 0xFFFF && !u->Err;) {
        const U32 op = u->T[at] & 0xFFFF;
        const U32 len = op == 0xFFFE ? u->T[at] >> 16 & 0x7FFF : (U32)Follow(op, u->Version), next = at + 1 + len;

        if (op == 0xFFFE) {
            at = next;
            continue;
        }
        /* side by side: both read before one of them writes */
        if (IsArithmetic(op) && (u->T[next] >> 30 & 1) && u->T[next] != 0xFFFF && IsArithmetic(u->T[next] & 0xFFFF)) {
            const U32 d = u->T[at + 1], e = u->T[next + 1];

            Pixel(u, at, op, 1);
            Pixel(u, next, u->T[next] & 0xFFFF, 2);
            Op1(u, MOV, Target(d) | (d & 0xF0000), REG(TEMP, PAIR) | XYZW);
            Op1(u, MOV, Target(e) | (e & 0xF0000), REG(TEMP, PAIR + 1) | XYZW);
            at = next + 1 + (U32)Follow(u->T[next] & 0xFFFF, u->Version);
            continue;
        }
        Pixel(u, at, op, 0);
        at = next;
    }
    Op1(u, MOV, 0x80000000u | 1u << 11 | ALL, REG(TEMP, 0) | XYZW);     /* oC0 = r0 */
    W(u, 0xFFFF);
    return u->Err;
}

/* corners: only a few instructions mean something else than later */
static int UpgradeCorners(UP *u)
{
    U32 at, k;

    for (at = 1; at < u->Words && u->T[at] != 0xFFFF;) {
        const U32 op = u->T[at] & 0xFFFF;
        const int len = op == 0xFFFE ? (int)(u->T[at] >> 16 & 0x7FFF) : Follow(op, 0);

        if (len < 0 || at + (U32)len >= u->Words)
            return SH_BAD;
        at += 1 + (U32)len;
    }
    if (at >= u->Words)
        return SH_BAD;
    W(u, 0xFFFE0200u);
    for (at = 1; u->T[at] != 0xFFFF && !u->Err;) {
        const U32 op = u->T[at] & 0xFFFF;
        const U32 len = op == 0xFFFE ? u->T[at] >> 16 & 0x7FFF : (U32)Follow(op, 0), *t = &u->T[at + 1];
        U32 begin, extra = 0;

        at += 1 + len;
        if (op == 0xFFFE)
            continue;
        if (op == DCL || op == DEF) {
            W(u, op | len << 24);
            for (k = 0; k < len; k++)
                W(u, t[k]);
            continue;
        }
        if ((op == MOV && TYPE(t[0]) == 3) || op == 78 || op == 79) {   /* a0.x: the whole number below; expp, logp: parts */
            const U32 x = REG(TEMP, 30), y = REG(TEMP, 31), d = t[0], m = d >> 16 & 15;

            begin = u->N;
            W(u, 0);
            W(u, x | ALL);
            W(u, t[1]);
            if (TYPE(t[1]) == CONSTANT && (t[1] >> 13 & 1)) {
                W(u, REG(3, 0));
                extra = 1;
            }
            u->Out[begin] = MOV | (2 + extra) << 24;
            if (op == MOV) {
                Op1(u, FRC, y | MASK(1), x | ONLY(0));
                Op2(u, ADD, x | MASK(1), x | ONLY(0), y | ONLY(0) | NEG);
                Op1(u, MOVA, REG(3, 0) | MASK(1), x | ONLY(0));
                continue;
            }
            /* results first into r31: the target may be the source */
            if (op == 78) {             /* 2^floor(x), rest, 2^x, 1 */
                Op1(u, FRC, y | MASK(2), x | ONLY(3));
                Op2(u, ADD, x | MASK(1), x | ONLY(3), y | ONLY(1) | NEG);
                Op1(u, EXP, y | MASK(1), x | ONLY(0));
                Op1(u, EXP, y | MASK(4), x | ONLY(3));
            } else {                    /* exponent, mantissa, logarithm, 1 */
                Op1(u, LOG, y | MASK(4), x | ONLY(3));
                Op1(u, FRC, x | MASK(1), y | ONLY(2));
                Op2(u, ADD, y | MASK(1), y | ONLY(2), x | ONLY(0) | NEG);
                Op1(u, EXP, y | MASK(2), x | ONLY(0));
            }
            Op2(u, SGE, y | MASK(8), x | ONLY(3), x | ONLY(3));         /* 1 */
            Op1(u, MOV, (d & ~0xF0000u) | MASK(m), y | XYZW);
            continue;
        }
        begin = u->N;
        W(u, 0);
        for (k = 0; k < len; k++) {
            W(u, t[k]);
            if (k > 0 && TYPE(t[k]) == CONSTANT && (t[k] >> 13 & 1)) {  /* c[a0.x + n]: later versions name the index in a word of its own */
                W(u, REG(3, 0));
                extra++;
            }
        }
        if (u->N > begin)
            u->Out[begin] = op | (len + extra) << 24;
    }
    W(u, 0xFFFF);
    return u->Err;
}

int ShUpgrade(const unsigned int *Tokens, unsigned int Words, const SH_STATE *S, unsigned int *Out, unsigned int Max, unsigned int *Got)
{
    UP u = {0};
    int e;

    u.T = Tokens;
    u.Words = Words;
    u.Out = Out;
    u.Max = Max;
    u.Version = Tokens[0] & 0xFF;
    u.Divide = S ? S->Divide & ~S->Cube : 0;
    if (Words < 2)
        return SH_BAD;
    if (Tokens[0] >> 16 == 0xFFFE && (Tokens[0] & 0xFFFF) <= 0x0101 && (Tokens[0] & 0xFFFF) >= 0x0100)
        e = UpgradeCorners(&u);
    else if (Tokens[0] >= 0xFFFF0101u && Tokens[0] <= 0xFFFF0104u)
        e = UpgradePixel(&u, S);
    else
        return SH_BAD;
    *Got = u.N;
    return u.Err ? u.Err : e;
}
