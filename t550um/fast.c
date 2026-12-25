/*
 * fast.c - long pixel programs of Windows' desktop, written anew.  Works on the text of the programs (Direct3D 9 shader
 * model 2.x) and knows nothing else, so it can be tested on a PC.
 *
 * Acrylic and its relatives take 200 to 460 instructions of the chip for every pixel of the screen: 112 ms for all of it.
 * But most of that is a calculation with the colours of the blurred background, a picture of about 86 x 114 pixels, and
 * another large part mixes a pattern of noise that the chip can mix by itself.
 */
#include "fast.h"

typedef unsigned int U32;

#define TEMPS       32
#define LINES       300                 /* instructions of a program */
#define LEAST       40                  /* numbers per pixel that have to be saved */

#define TYPE(T)     (((T) >> 28 & 7) | ((T) >> 8 & 0x18))
#define NUMBER(T)   ((T) & 0x7FF)
#define MASK(T)     ((T) >> 16 & 15)
#define SWIZZLE(T, C) ((T) >> (16 + 2 * (C)) & 3)
#define CHANGE(T)   ((T) >> 24 & 15)    /* of a source: 1 = minus */

enum { T_TEMP = 0, T_INPUT = 1, T_CONST = 2, T_COORD = 3, T_COLOR = 8, T_SAMPLER = 10 };
enum { O_MOV = 1, O_ADD, O_SUB, O_MAD, O_MUL, O_RCP, O_RSQ, O_DP3, O_DP4, O_MIN, O_MAX, O_SLT, O_SGE, O_EXP, O_LOG, O_LRP = 18, O_FRC = 19, O_DCL = 31, O_POW = 32, O_ABS = 35,
       O_TEXLD = 66, O_DEF = 81, O_CMP = 88, O_DP2ADD = 90 };

typedef struct _TEXT {
    const U32 *T;
    U32        N, At[LINES];            /* its instructions, without declarations */
    U32        Head;                    /* words of declarations before them */
    U32        Top;                     /* first register that it does not use */
} TEXT;

static U32 Size(U32 T)
{
    return (T & 0xFFFF) == 0xFFFE ? (T >> 16 & 0x7FFF) + 1 : (T >> 24 & 15) + 1;
}

static U32 Sources(U32 Op)              /* 99 = not known here: the program stays as it is */
{
    switch (Op) {
    case O_MOV: case O_RCP: case O_RSQ: case O_EXP: case O_LOG: case O_FRC: case O_ABS:
        return 1;
    case O_ADD: case O_SUB: case O_MUL: case O_DP3: case O_DP4: case O_MIN: case O_MAX: case O_SLT: case O_SGE: case O_POW: case O_TEXLD:
        return 2;
    case O_MAD: case O_LRP: case O_CMP: case O_DP2ADD:
        return 3;
    default:
        return 99;
    }
}

/* which components of source S number C of the result depends on */
static U32 Reads(U32 Op, U32 S, U32 T, U32 C)
{
    U32 k, m = 0, n;

    switch (Op) {
    case O_RCP: case O_RSQ: case O_EXP: case O_LOG: case O_POW:
        return 1u << SWIZZLE(T, 0);
    case O_DP3: n = 3; break;
    case O_DP4: n = 4; break;
    case O_DP2ADD: n = S == 2 ? 1 : 2; break;
    case O_TEXLD: n = S == 0 ? 2 : 0; break;            /* flat pictures only, see Open */
    default:
        return 1u << SWIZZLE(T, C);
    }
    for (k = 0; k < n; k++)
        m |= 1u << SWIZZLE(T, k);
    return m;
}

static int Open(TEXT *X, const U32 *T, U32 Words)
{
    U32 i, k;

    X->T = T;
    X->N = 0;
    X->Head = 1;
    X->Top = 0;
    if (Words < 3 || T[0] >> 16 != 0xFFFF || (T[0] >> 8 & 255) != 2 || T[Words - 1] != 0xFFFF)
        return 0;
    for (i = 1; i < Words - 1; i += Size(T[i])) {
        const U32 op = T[i] & 0xFFFF, n = Size(T[i]);

        if (i + n >= Words)
            return 0;
        if (op == 0xFFFE) {             /* a remark */
            if (X->N != 0)
                return 0;
            X->Head = i + n;
            continue;
        }
        if (op == O_DEF || op == O_DCL) {
            if (X->N != 0 || (op == O_DCL && TYPE(T[i + 2]) == T_SAMPLER && (T[i + 1] >> 27 & 15) != 2))
                return 0;
            X->Head = i + n;
            continue;
        }
        if (X->N == LINES || Sources(op) == 99 || n != 2 + Sources(op) || T[i] & 0x10FF0000)      /* no conditions, no other ways to read a picture */
            return 0;
        for (k = 1; k < n; k++) {
            const U32 a = T[i + k], ty = TYPE(a);

            if (a >> 13 & 1)            /* no numbers of registers that are worked out */
                return 0;
            if (k == 1 ? ty != T_TEMP && !(ty == T_COLOR && NUMBER(a) == 0) : ty != T_TEMP && ty != T_INPUT && ty != T_CONST && ty != T_COORD && ty != T_SAMPLER)
                return 0;
            if (k > 1 && (ty == T_SAMPLER) != (op == O_TEXLD && k == 3))
                return 0;
            if (ty == T_TEMP) {
                if (NUMBER(a) >= TEMPS)
                    return 0;
                if (NUMBER(a) + 1 > X->Top)
                    X->Top = NUMBER(a) + 1;
            }
        }
        X->At[X->N++] = i;
    }
    return X->N != 0 && i == Words - 1;
}

/* ---- the noise ---- */

enum { V_A, V_B, V_D, V_E, V_W, V_C, V_R, V_VARS, V_NUM };      /* registers of the pattern: four of its own, distance (was: size), place, rectangle; or a fixed number */

typedef struct _PART { unsigned char Var, Swizzle[4], Minus; float Num; } PART;
typedef struct _STEP { unsigned char Op, Var, Mask; PART S[3]; } STEP;

#define Q(V, a, b, c, d)    {V, {a, b, c, d}, 0, 0}
#define M(V, a, b, c, d)    {V, {a, b, c, d}, 1, 0}
#define K(X)                {V_NUM, {0, 0, 0, 0}, 0, X}

/* "repeat inside of the rectangle R (left, top, right, bottom), mix four neighbours": A comes out */
static const STEP g_Noise[] = {
    {O_MUL, V_A, 3,  {Q(V_W, 0, 1, 2, 3), Q(V_C, 0, 1, 2, 3)}},
    {O_FRC, V_A, 12, {Q(V_A, 0, 1, 0, 1)}},
    {O_ADD, V_A, 3,  {M(V_A, 2, 3, 2, 3), Q(V_A, 0, 1, 2, 3)}},
    {O_ADD, V_A, 3,  {Q(V_A, 0, 1, 2, 3), K(0.5f)}},
    {O_MAD, V_W, 3,  {Q(V_C, 0, 1, 2, 3), Q(V_W, 0, 1, 2, 3), M(V_A, 0, 1, 2, 3)}},
    {O_CMP, V_B, 3,  {M(V_W, 0, 1, 2, 3), K(0), K(1)}},
    {O_CMP, V_B, 12, {Q(V_W, 0, 1, 0, 1), K(0), K(-1)}},
    {O_ABS, V_W, 3,  {Q(V_W, 0, 1, 2, 3)}},
    {O_ADD, V_B, 3,  {Q(V_B, 2, 3, 2, 3), Q(V_B, 0, 1, 2, 3)}},
    {O_ADD, V_A, 12, {Q(V_A, 0, 1, 0, 1), Q(V_B, 0, 1, 0, 1)}},
    {O_MAD, V_A, 15, {Q(V_A, 0, 1, 2, 3), Q(V_W, 2, 3, 2, 3), M(V_R, 0, 1, 0, 1)}},
    {O_ADD, V_B, 15, {M(V_R, 0, 1, 0, 1), Q(V_R, 2, 3, 2, 3)}},
    {O_RCP, V_D, 5,  {Q(V_B, 2, 2, 2, 2)}},
    {O_RCP, V_D, 10, {Q(V_B, 3, 3, 3, 3)}},
    {O_MUL, V_A, 15, {Q(V_A, 0, 1, 2, 3), Q(V_D, 0, 1, 2, 3)}},
    {O_ABS, V_D, 15, {Q(V_A, 0, 1, 2, 3)}},
    {O_FRC, V_D, 15, {Q(V_D, 0, 1, 2, 3)}},
    {O_CMP, V_A, 15, {Q(V_A, 0, 1, 2, 3), Q(V_D, 0, 1, 2, 3), M(V_D, 0, 1, 2, 3)}},
    {O_MUL, V_D, 15, {Q(V_B, 0, 1, 2, 3), Q(V_A, 0, 1, 2, 3)}},
    {O_MAD, V_A, 15, {Q(V_A, 0, 1, 2, 3), Q(V_B, 0, 1, 2, 3), Q(V_B, 0, 1, 2, 3)}},
    {O_CMP, V_A, 15, {Q(V_D, 0, 1, 2, 3), Q(V_D, 0, 1, 2, 3), Q(V_A, 0, 1, 2, 3)}},
    {O_ADD, V_A, 15, {Q(V_A, 0, 1, 2, 3), Q(V_R, 0, 1, 0, 1)}},
    {O_MOV, V_B, 3,  {Q(V_A, 0, 3, 2, 3)}},
    {O_MOV, V_D, 3,  {Q(V_A, 2, 3, 2, 3)}},
    {O_TEXLD, V_B, 15, {Q(V_B, 0, 1, 2, 3)}},
    {O_TEXLD, V_D, 15, {Q(V_D, 0, 1, 2, 3)}},
    {O_LRP, V_E, 15, {Q(V_W, 0, 0, 0, 0), Q(V_D, 0, 1, 2, 3), Q(V_B, 0, 1, 2, 3)}},
    {O_MOV, V_B, 3,  {Q(V_A, 2, 1, 2, 3)}},
    {O_TEXLD, V_B, 15, {Q(V_B, 0, 1, 2, 3)}},
    {O_TEXLD, V_A, 15, {Q(V_A, 0, 1, 2, 3)}},
    {O_LRP, V_D, 15, {Q(V_W, 0, 0, 0, 0), Q(V_B, 0, 1, 2, 3), Q(V_A, 0, 1, 2, 3)}},
    {O_LRP, V_A, 15, {Q(V_W, 1, 1, 1, 1), Q(V_E, 0, 1, 2, 3), Q(V_D, 0, 1, 2, 3)}},
};
#define STEPS ((U32)(sizeof(g_Noise) / sizeof(g_Noise[0])))

static U32 Bits(float F)
{
    union { float F; U32 U; } x;

    x.F = F;
    return x.U;
}

/* what the text itself gives constant N, component C; 0 = nothing */
static int Fixed(const TEXT *X, U32 N, U32 C, U32 *V)
{
    U32 i;

    for (i = 1; i < X->Head; i += Size(X->T[i])) {
        if ((X->T[i] & 0xFFFF) == O_DEF && NUMBER(X->T[i + 1]) == N) {
            *V = X->T[i + 2 + C];
            return 1;
        }
    }
    return 0;
}

static int Same(const TEXT *X, U32 L, U32 *Var, U32 *Sampler)   /* does the pattern begin at line L? */
{
    U32 n, k, c;

    for (k = 0; k < V_VARS; k++)
        Var[k] = ~0u;
    *Sampler = ~0u;
    for (n = 0; n < STEPS; n++) {
        const STEP *p = &g_Noise[n];
        const U32 *a = X->T + X->At[L + n];

        if ((a[0] & 0xFFFF) != p->Op || TYPE(a[1]) != T_TEMP || MASK(a[1]) != p->Mask || (a[1] >> 20 & 15) != 0)
            return 0;
        for (k = 0; k < Sources(p->Op); k++) {
            const PART *s = &p->S[k];
            const U32 t = a[2 + k];

            if (p->Op == O_TEXLD && k == 1) {
                if (*Sampler == ~0u)
                    *Sampler = NUMBER(t);
                if (*Sampler != NUMBER(t))
                    return 0;
                continue;
            }
            if (s->Var == V_NUM) {
                for (c = 0; c < 4; c++) {
                    U32 v;

                    if (!(p->Mask >> c & 1))
                        continue;
                    if (TYPE(t) != T_CONST || CHANGE(t) > 1 || !Fixed(X, NUMBER(t), SWIZZLE(t, c), &v))
                        return 0;
                    if (((v ^ CHANGE(t) << 31) & 0x7FFFFFFF) == 0 ? Bits(s->Num) << 1 != 0 : (v ^ CHANGE(t) << 31) != Bits(s->Num))
                        return 0;
                }
                continue;
            }
            if (TYPE(t) != T_TEMP || CHANGE(t) != s->Minus)
                return 0;
            if (Var[s->Var] == ~0u)
                Var[s->Var] = NUMBER(t);
            if (Var[s->Var] != NUMBER(t))
                return 0;
            for (c = 0; c < 4; c++) {
                if ((p->Op == O_TEXLD ? c < 2 : p->Op == O_RCP ? c == 0 : p->Mask >> c & 1) && SWIZZLE(t, c) != s->Swizzle[c])
                    return 0;
            }
        }
        if (Var[p->Var] == ~0u)
            Var[p->Var] = NUMBER(a[1]);
        if (Var[p->Var] != NUMBER(a[1]))
            return 0;
    }
    for (n = 0; n < V_VARS; n++) {
        for (k = 0; k < n; k++) {
            if (Var[n] == Var[k])
                return 0;
        }
    }
    return 1;
}

/* is component mask M of register R read after line L, before it is written again? */
static int Alive(const TEXT *X, U32 L, U32 R, U32 M)
{
    U32 k, c;

    for (; L < X->N && M != 0; L++) {
        const U32 *a = X->T + X->At[L], op = a[0] & 0xFFFF;

        for (k = 0; k < Sources(op); k++) {
            if (TYPE(a[2 + k]) != T_TEMP || NUMBER(a[2 + k]) != R)
                continue;
            for (c = 0; c < 4; c++) {
                if (MASK(a[1]) >> c & 1 && Reads(op, k, a[2 + k], c) & M)
                    return 1;
            }
        }
        if (TYPE(a[1]) == T_TEMP && NUMBER(a[1]) == R)
            M &= ~MASK(a[1]);
    }
    return 0;
}

#define DST(R, M)   (0x80000000u | (R) | (U32)(M) << 16)
#define SRC(R, S)   (0x80000000u | (R) | (U32)(S) << 16)
#define SW(a, b, c, d) ((a) | (b) << 2 | (c) << 4 | (d) << 6)
#define NEG         0x01000000u
#define ALL         SW(0, 1, 2, 3)

unsigned int FastNoise(unsigned int *T, unsigned int Words)
{
    TEXT x;
    U32 l, v[V_VARS], sampler, o, i, from, to;

    if (!Open(&x, T, Words))
        return Words;
    for (l = 0; l + STEPS <= x.N; l++) {
        if (!Same(&x, l, v, &sampler))
            continue;
        if (Alive(&x, l + STEPS, v[V_B], 15) || Alive(&x, l + STEPS, v[V_D], 15) || Alive(&x, l + STEPS, v[V_E], 15) || Alive(&x, l + STEPS, v[V_W], 3))
            continue;
        from = x.At[l];
        to = l + STEPS < x.N ? x.At[l + STEPS] : Words - 1;
        o = from;
#define P1(Op, D, A)        (T[o] = 0x02000000u | (Op), T[o + 1] = (D), T[o + 2] = (A), o += 3)
#define P2(Op, D, A, B)     (T[o] = 0x03000000u | (Op), T[o + 1] = (D), T[o + 2] = (A), T[o + 3] = (B), o += 4)
#define P3(Op, D, A, B, C)  (T[o] = 0x04000000u | (Op), T[o + 1] = (D), T[o + 2] = (A), T[o + 3] = (B), T[o + 4] = (C), o += 5)
        P2(O_ADD, DST(v[V_B], 3), SRC(v[V_R], SW(2, 3, 2, 3)), SRC(v[V_R], ALL) | NEG);                 /* size of the rectangle */
        P1(O_RCP, DST(v[V_D], 1), SRC(v[V_B], SW(0, 0, 0, 0)));
        P1(O_RCP, DST(v[V_D], 2), SRC(v[V_B], SW(1, 1, 1, 1)));
        P2(O_ADD, DST(v[V_A], 3), SRC(v[V_C], ALL), SRC(v[V_R], ALL) | NEG);
        P2(O_MUL, DST(v[V_A], 3), SRC(v[V_A], ALL), SRC(v[V_D], ALL));
        P1(O_FRC, DST(v[V_A], 3), SRC(v[V_A], ALL));
        P3(O_MAD, DST(v[V_A], 3), SRC(v[V_A], ALL), SRC(v[V_B], ALL), SRC(v[V_R], ALL));
        P2(O_TEXLD, DST(v[V_A], 15), SRC(v[V_A], ALL), 0xA0E40800u | sampler);
        for (i = to; i < Words; i++)
            T[o++] = T[i];
        return o;
    }
    return Words;
}

/* ---- the part that depends on one picture only ---- */

enum { C_CONST, C_SMALL, C_FULL };      /* the same for all pixels; the same for all pixels that see the same place of the small picture; anything */

#define NOWHERE 0xFF

typedef struct _FLOW {
    unsigned char Class[LINES][4];      /* of every number that an instruction works out */
    unsigned char Keep[LINES][4];       /* place 0..3 in the picture between A and B, or NOWHERE */
    U32           Kept, Saved;
} FLOW;

static int Follow(const TEXT *X, U32 Sampler, FLOW *F)
{
    unsigned char cls[TEMPS][4];
    unsigned short by[TEMPS][4];        /* line that wrote it */
    U32 l, k, c, r;

    for (r = 0; r < TEMPS; r++) {
        for (c = 0; c < 4; c++) {
            cls[r][c] = C_FULL;         /* never written: not to be touched */
            by[r][c] = LINES;
        }
    }
    F->Kept = F->Saved = 0;
    for (l = 0; l < X->N; l++) {
        const U32 *a = X->T + X->At[l], op = a[0] & 0xFFFF, out = TYPE(a[1]) != T_TEMP;
        unsigned char now[4];

        for (c = 0; c < 4; c++) {
            F->Keep[l][c] = NOWHERE;
            now[c] = C_CONST;
            if (!(MASK(a[1]) >> c & 1)) {
                F->Class[l][c] = C_CONST;
                continue;
            }
            if (op == O_TEXLD && NUMBER(a[3]) == Sampler) {
                now[c] = C_SMALL;
            } else {
                for (k = 0; k < Sources(op); k++) {
                    const U32 t = a[2 + k], m = Reads(op, k, t, c);

                    if (TYPE(t) == T_INPUT || TYPE(t) == T_COORD) {
                        now[c] = C_FULL;
                    } else if (TYPE(t) == T_TEMP) {
                        for (r = 0; r < 4; r++) {
                            if (m >> r & 1 && cls[NUMBER(t)][r] > now[c])
                                now[c] = cls[NUMBER(t)][r];
                        }
                    }
                }
                if (out || (op == O_TEXLD && now[c] != C_CONST))        /* a picture that is read at a place that depends on the small one: every pixel by itself */
                    now[c] = C_FULL;
            }
            F->Class[l][c] = now[c];
        }
        for (c = 0; c < 4; c++) {       /* numbers of the small part that the rest needs */
            if (!(MASK(a[1]) >> c & 1) || now[c] != C_FULL || (op == O_TEXLD && NUMBER(a[3]) == Sampler))
                continue;
            for (k = 0; k < Sources(op); k++) {
                const U32 t = a[2 + k], m = TYPE(t) == T_TEMP ? Reads(op, k, t, c) : 0;

                for (r = 0; r < 4; r++) {
                    if (!(m >> r & 1) || cls[NUMBER(t)][r] != C_SMALL || F->Keep[by[NUMBER(t)][r]][r] != NOWHERE)
                        continue;
                    if (F->Kept == 4)
                        return 0;
                    F->Keep[by[NUMBER(t)][r]][r] = (unsigned char)F->Kept++;
                }
            }
        }
        for (c = 0; c < 4; c++) {
            if (!(MASK(a[1]) >> c & 1) || out)
                continue;
            cls[NUMBER(a[1])][c] = now[c];
            by[NUMBER(a[1])][c] = (unsigned short)l;
            if (now[c] == C_SMALL)
                F->Saved++;
        }
    }
    return F->Kept != 0;
}

int FastSplit(const unsigned int *T, unsigned int Words, unsigned int *A, unsigned int *B, unsigned int Room, FAST_SPLIT *S)
{
    static FLOW flow, best;
    TEXT x;
    U32 s, l, c, k, i, a = 0, b = 0, way, reads[16];

    if (!Open(&x, T, Words) || x.Top >= TEMPS || Words + 16 * 4 > Room)
        return 0;
    for (s = 0; s < 16; s++)
        reads[s] = 0;
    for (l = 0; l < x.N; l++) {
        if ((T[x.At[l]] & 0xFFFF) == O_TEXLD)
            reads[NUMBER(T[x.At[l] + 3]) & 15]++;
    }
    S->Sampler = 16;
    best.Saved = 0;
    for (s = 0; s < 16; s++) {
        if (reads[s] == 1 && Follow(&x, s, &flow) && flow.Saved > best.Saved) {
            best = flow;
            S->Sampler = s;
        }
    }
    if (S->Sampler == 16 || best.Saved < LEAST)
        return 0;
    s = S->Sampler;
    way = x.Top;                        /* a register for the numbers on their way from A to B */

    /* declarations: all of them for B, only the numbers and the one picture for A, and set 0 */
    A[a++] = T[0];
    for (i = 1; i < x.Head; i += Size(T[i])) {
        if ((T[i] & 0xFFFF) == O_DEF || ((T[i] & 0xFFFF) == O_DCL && TYPE(T[i + 2]) == T_SAMPLER && NUMBER(T[i + 2]) == s)) {
            for (k = 0; k < Size(T[i]); k++)
                A[a++] = T[i + k];
        }
    }
    A[a++] = 0x02000000u | O_DCL;
    A[a++] = 0x80000000;
    A[a++] = 0xB00F0000;
    for (i = 0; i < x.Head; i++)
        B[b++] = T[i];

    for (l = 0; l < x.N; l++) {
        const U32 *t = T + x.At[l], n = Size(t[0]), dst = NUMBER(t[1]);
        U32 low = 0, rest = 0, keep = 0, sw = 0, last = 0;

        if (a + n + 16 > Room || b + n + 8 > Room)
            return 0;
        for (c = 0; c < 4; c++) {
            if (!(MASK(t[1]) >> c & 1))
                continue;
            low |= (U32)(best.Class[l][c] != C_FULL) << c;
            rest |= (U32)(best.Class[l][c] != C_SMALL) << c;
        }
        if ((t[0] & 0xFFFF) == O_TEXLD && NUMBER(t[3]) == s) {
            A[a++] = t[0];              /* set 0 is the place itself */
            A[a++] = t[1];
            A[a++] = 0xB0E40000;
            A[a++] = t[3];
            B[b++] = t[0];              /* the other picture, at the place that the program has worked out */
            B[b++] = DST(way, 15);
            B[b++] = t[2];
            B[b++] = t[3];
        } else {
            if (low && TYPE(t[1]) == T_TEMP) {
                A[a++] = t[0];
                A[a++] = (t[1] & ~0xF0000u) | low << 16;
                for (k = 2; k < n; k++)
                    A[a++] = t[k];
            }
            if (rest) {
                B[b++] = t[0];
                B[b++] = (t[1] & ~0xF0000u) | rest << 16;
                for (k = 2; k < n; k++)
                    B[b++] = t[k];
            }
        }
        for (c = 0; c < 4; c++) {
            const U32 to = best.Keep[l][c];

            if (to == NOWHERE)
                continue;
            A[a++] = 0x02000000u | O_MOV;
            A[a++] = DST(way, 1u << to);
            A[a++] = SRC(dst, SW(c, c, c, c));
            keep |= 1u << c;
            last = to;
        }
        if (keep) {
            for (c = 0; c < 4; c++)
                sw |= (keep >> c & 1 ? (U32)best.Keep[l][c] : last) << 2 * c;
            B[b++] = 0x02000000u | O_MOV;
            B[b++] = DST(dst, keep);
            B[b++] = SRC(way, sw);
        }
    }
    for (c = best.Kept; c < 4; c++) {   /* the rest of the picture between them gets something, too */
        A[a++] = 0x02000000u | O_MOV;
        A[a++] = DST(way, 1u << c);
        A[a++] = SRC(way, 0);
    }
    A[a++] = 0x02000000u | O_MOV;
    A[a++] = 0x800F0800;
    A[a++] = SRC(way, ALL);
    A[a++] = 0xFFFF;
    B[b++] = 0xFFFF;
    S->Saved = best.Saved;
    S->WordsA = a;
    S->WordsB = b;
    return 1;
}

/* ---- what is the same for all pixels ---- */

#define PLAIN       1                   /* only a copy of a constant: as good as the constant itself */
#define WORKED      2

static int Foldable(U32 Op)
{
    return Op != O_TEXLD && Op != O_EXP && Op != O_LOG && Op != O_POW;
}

unsigned int FastFold(unsigned int *T, unsigned int Words, unsigned int Room, unsigned int First, unsigned int *List, unsigned int ListRoom, unsigned int *ListWords)
{
    static U32 old[2048];
    static unsigned char kind[LINES][4], keep[LINES][4];        /* 0 = every pixel its own; place among the results */
    unsigned char now[TEMPS][4];
    unsigned short by[TEMPS][4];
    TEXT x;
    U32 l, k, c, r, i, o, n = 0, kept = 0, worked = 0;

    *ListWords = 0;
    if (Words > sizeof(old) / sizeof(old[0]) || !Open(&x, T, Words))
        return Words;
    for (r = 0; r < TEMPS; r++) {
        for (c = 0; c < 4; c++) {
            now[r][c] = 0;
            by[r][c] = LINES;
        }
    }
    for (l = 0; l < x.N; l++) {
        const U32 *a = T + x.At[l], op = a[0] & 0xFFFF, out = TYPE(a[1]) != T_TEMP;
        unsigned char is[4];

        for (c = 0; c < 4; c++) {
            kind[l][c] = 0;
            keep[l][c] = NOWHERE;
            is[c] = 0;
            if (!(MASK(a[1]) >> c & 1) || out || !Foldable(op))
                continue;
            is[c] = op == O_MOV && (a[1] >> 20 & 15) == 0 ? PLAIN : WORKED;
            for (k = 0; k < Sources(op); k++) {
                const U32 t = a[2 + k], m = Reads(op, k, t, c);

                if (CHANGE(t) > 1)
                    is[c] = 0;
                if (TYPE(t) == T_CONST) {
                    if (NUMBER(t) >= First && NUMBER(t) < First + FAST_FOLDS)
                        return Words;   /* done already */
                    continue;
                }
                if (TYPE(t) != T_TEMP)
                    is[c] = 0;
                for (r = 0; r < 4 && is[c]; r++) {
                    if (m >> r & 1)
                        is[c] = now[NUMBER(t)][r] == 0 ? 0 : now[NUMBER(t)][r] > is[c] ? now[NUMBER(t)][r] : is[c];
                }
            }
            kind[l][c] = is[c];
        }
        for (c = 0; c < 4; c++) {       /* results that a pixel needs */
            if (!(MASK(a[1]) >> c & 1) || is[c])
                continue;
            for (k = 0; k < Sources(op); k++) {
                const U32 t = a[2 + k], m = TYPE(t) == T_TEMP ? Reads(op, k, t, c) : 0;

                for (r = 0; r < 4; r++) {
                    if (!(m >> r & 1) || now[NUMBER(t)][r] != WORKED || keep[by[NUMBER(t)][r]][r] != NOWHERE)
                        continue;
                    if (kept == 4 * FAST_FOLDS)
                        return Words;
                    keep[by[NUMBER(t)][r]][r] = (unsigned char)kept++;
                }
            }
        }
        for (c = 0; c < 4; c++) {
            if (!(MASK(a[1]) >> c & 1) || out)
                continue;
            now[NUMBER(a[1])][c] = is[c];
            by[NUMBER(a[1])][c] = (unsigned short)l;
            worked += is[c] == WORKED;
        }
    }
    if (kept == 0 || worked == 0 || Words + 3 * kept > Room || Words + 3 * kept > ListRoom)     /* so there is room for all of it */
        return Words;
    for (i = 0; i < Words; i++)
        old[i] = T[i];
    x.T = old;
    for (i = 1; i < x.Head; i += Size(old[i])) {        /* the numbers that the text itself gives */
        if ((old[i] & 0xFFFF) != O_DEF)
            continue;
        for (k = 0; k < 6; k++)
            List[n++] = old[i + k];
    }
    o = x.Head;
    for (l = 0; l < x.N; l++) {
        const U32 *a = old + x.At[l], size = Size(a[0]);
        U32 same = 0, rest = 0;

        for (c = 0; c < 4; c++) {
            if (!(MASK(a[1]) >> c & 1))
                continue;
            same |= (U32)(kind[l][c] != 0) << c;
            rest |= (U32)(kind[l][c] != WORKED) << c;
        }
        if (same) {
            List[n++] = a[0];
            List[n++] = (a[1] & ~0xF0000u) | same << 16;
            for (k = 2; k < size; k++)
                List[n++] = a[k];
        }
        if (rest) {
            T[o++] = a[0];
            T[o++] = (a[1] & ~0xF0000u) | rest << 16;
            for (k = 2; k < size; k++)
                T[o++] = a[k];
        }
        for (c = 0; c < 4; c++) {
            const U32 to = keep[l][c];

            if (to == NOWHERE)
                continue;
            List[n++] = 0x02000000u | O_MOV;            /* into the constant */
            List[n++] = 0xA0000000u | (First + to / 4) | 1u << (16 + to % 4);
            List[n++] = SRC(NUMBER(a[1]), SW(c, c, c, c));
            T[o++] = 0x02000000u | O_MOV;
            T[o++] = DST(NUMBER(a[1]), 1u << c);
            T[o++] = 0xA0000000u | (First + to / 4) | SW(to % 4, to % 4, to % 4, to % 4) << 16;
        }
    }
    T[o++] = 0xFFFF;
    *ListWords = n;
    return o;
}

static float Times(float A, float B)    /* Direct3D 9: 0 times anything is 0 */
{
    return A == 0 || B == 0 ? 0.0f : A * B;
}

static float Part(float V)              /* what is behind the point, 0 <= x < 1 */
{
    float w;

    if (!(V > -8388608.0f && V < 8388608.0f))
        return 0.0f;
    w = V - (float)(int)V;
    return w < 0 ? w + 1.0f : w;
}

static float Root(float V)              /* 1 / root */
{
    union { float F; U32 U; } x;
    double r, v;
    U32 i;

    V = V < 0 ? -V : V;
    if (V == 0)
        return 1.1529215e18f;
    x.F = V;
    x.U = 0x5F3759DFu - (x.U >> 1);
    r = x.F;
    v = V;
    for (i = 0; i < 5; i++)             /* twice as many right digits every time: more than a float has */
        r = r * (1.5 - 0.5 * v * r * r);
    return (float)r;
}

void FastWork(const unsigned int *List, unsigned int Words, float (*C)[4])
{
    float reg[TEMPS][4] = {{0}}, own[32][4];
    U32 i, k, c, have = 0;

    for (i = 0; i + 1 < Words; i += Size(List[i])) {
        const U32 *a = List + i, op = a[0] & 0xFFFF, dst = NUMBER(a[1]);
        float s[3][4] = {{0}}, r[4] = {0};

        if (op == O_DEF) {
            for (c = 0; c < 4 && dst < 32; c++) {
                union { U32 U; float F; } x;

                x.U = a[2 + c];
                own[dst][c] = x.F;
                have |= 1u << dst;
            }
            continue;
        }
        for (k = 0; k < Sources(op) && k < 3; k++) {
            const U32 t = a[2 + k], n = NUMBER(t);
            const float *from = TYPE(t) == T_TEMP ? reg[n % TEMPS] : n < 32 && have >> n & 1 ? own[n] : C[n & 255];

            for (c = 0; c < 4; c++)
                s[k][c] = CHANGE(t) == 1 ? -from[SWIZZLE(t, c)] : from[SWIZZLE(t, c)];
        }
        for (c = 0; c < 4; c++) {
            const float x = s[0][c], y = s[1][c], z = s[2][c];

            switch (op) {
            case O_MOV: r[c] = x; break;
            case O_ADD: r[c] = x + y; break;
            case O_SUB: r[c] = x - y; break;
            case O_MAD: r[c] = Times(x, y) + z; break;
            case O_MUL: r[c] = Times(x, y); break;
            case O_RCP: r[c] = s[0][0] == 0 ? 1.1529215e18f : 1.0f / s[0][0]; break;
            case O_RSQ: r[c] = Root(s[0][0]); break;
            case O_DP3: r[c] = Times(s[0][0], s[1][0]) + Times(s[0][1], s[1][1]) + Times(s[0][2], s[1][2]); break;
            case O_DP4: r[c] = Times(s[0][0], s[1][0]) + Times(s[0][1], s[1][1]) + Times(s[0][2], s[1][2]) + Times(s[0][3], s[1][3]); break;
            case O_DP2ADD: r[c] = Times(s[0][0], s[1][0]) + Times(s[0][1], s[1][1]) + s[2][0]; break;
            case O_MIN: r[c] = x < y ? x : y; break;
            case O_MAX: r[c] = x >= y ? x : y; break;
            case O_SLT: r[c] = x < y ? 1.0f : 0.0f; break;
            case O_SGE: r[c] = x >= y ? 1.0f : 0.0f; break;
            case O_LRP: r[c] = Times(x, y - z) + z; break;
            case O_FRC: r[c] = Part(x); break;
            case O_ABS: r[c] = x < 0 ? -x : x; break;
            case O_CMP: r[c] = x >= 0 ? y : z; break;
            default: break;
            }
            if (a[1] >> 20 & 1)
                r[c] = r[c] < 0 ? 0.0f : r[c] > 1 ? 1.0f : r[c];
        }
        for (c = 0; c < 4; c++) {
            if (!(MASK(a[1]) >> c & 1))
                continue;
            if (TYPE(a[1]) == T_TEMP)
                reg[dst % TEMPS][c] = r[c];
            else if (dst < 256)
                C[dst][c] = r[c];
        }
    }
}
