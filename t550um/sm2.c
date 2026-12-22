/*
 * sm2.c - shader model 2 -> Adreno a3xx (see sm2.h)
 *
 * Direct3D's programs work on groups of four numbers, the chip on single ones: every instruction becomes one or more
 * for each number that is written.  Encodings, waiting times and flags follow Mesa's ir3 compiler (isa/ir3-cat*.xml,
 * ir3_delay.c, ir3_legalize.c; MIT licence).
 */
#include "sm2.h"

typedef unsigned int       U32;
typedef unsigned long long U64;

/* ---- the chip's instructions, before they are put together ---- */

enum {                                  /* kind << 8 | number (bits 53-58, cat3: 55-58) */
    I_NOP = 0x000, I_KILL = 0x005, I_END = 0x006,
    I_MOV = 0x100, I_MOVI, I_U2F, I_F2S, I_ADDR, I_MOVREL,
    I_ADD = 0x200, I_MIN = 0x201, I_MAX = 0x202, I_MUL = 0x203, I_SIGN = 0x204, I_CMPS = 0x205, I_ABSNEG = 0x206,
    I_FLOOR = 0x209, I_RNDNE = 0x20B, I_BARY = 0x239,
    I_MAD = 0x307, I_SEL = 0x309,
    I_RCP = 0x400, I_RSQ = 0x401, I_LOG2 = 0x402, I_EXP2 = 0x403, I_SIN = 0x404, I_COS = 0x405,
    I_SAM = 0x503, I_SAMB = 0x504
};
#define KIND(op) ((op) >> 8)

enum { C_LT, C_LE, C_GT, C_GE, C_EQ, C_NE };

#define F_REG    0
#define F_CONST  1
#define F_INT    2                      /* small whole number in the instruction */

typedef struct _SRC {
    unsigned short Num;                 /* 4 * register + component, or the number */
    unsigned char  File, Neg, Abs;
} SRC;

typedef struct _INS {
    unsigned short Op;
    unsigned char  Dst, Mask;           /* Mask: number of results after Dst (cat5: bits) */
    unsigned char  Sat, Cond, N, Samp, Three, Last;
    U32            Imm;
    SRC            S[3];
} INS;

#define P0       248                    /* p0.x, the condition of kill */
#define A0       244                    /* a0.x, the index for constants */
#define REGS     192                    /* 48 registers */
#define MAX_INS  900

typedef struct _TR {
    const U32  *T;
    U32         Words;
    SH_PROGRAM *P;
    int         Pixel, Err;
    INS         I[MAX_INS];
    U32         N;
    /* where Direct3D's registers live: first number of the group of four, SH_NONE = nowhere yet */
    unsigned char Temp[32], In[16], Tex[8], Out[16], Addr;
    U32         Next;                   /* next free group */
    U32         Scratch, ScratchTop;    /* numbers for one instruction, and the most ever used */
    U32         ScratchBase;
    /* constants */
    unsigned short Where[256];          /* constant of the program -> place, 0xFFFF = none */
    unsigned char  Defd[256];
    U32         DefVal[256][4];
    int         Relative;
    unsigned char Read[16], ReadT[8];   /* components of the inputs that are read (pixel program) */
} TR;

static void Zero(void *P, unsigned long N)
{
    volatile unsigned char *b = P;

    while (N--)
        *b++ = 0;
}

static void Fail(TR *t, int Why)
{
    if (t->Err == SH_OK)
        t->Err = Why;
}

static SRC Reg(U32 Num)
{
    SRC s = {0, F_REG, 0, 0};

    s.Num = (unsigned short)Num;
    return s;
}

static SRC Neg(SRC s)
{
    s.Neg ^= 1;
    return s;
}

static SRC Abs(SRC s)
{
    s.Abs = 1;
    s.Neg = 0;
    return s;
}

static INS *Put(TR *t, U32 Op, U32 Dst)
{
    INS *i;

    if (t->N >= MAX_INS) {
        Fail(t, SH_BIG);
        t->N = 0;
    }
    i = &t->I[t->N++];
    Zero(i, sizeof(*i));
    i->Op = (unsigned short)Op;
    i->Dst = (unsigned char)Dst;
    i->Mask = 1;
    return i;
}

/* one number for the current instruction of Direct3D */
static U32 Some(TR *t, U32 Count)
{
    U32 r;

    if (Count > 1)                      /* neighbours: start at a whole register */
        t->Scratch = (t->Scratch + 3) & ~3u;
    r = t->ScratchBase + t->Scratch;
    t->Scratch += Count;
    if (t->Scratch > t->ScratchTop)
        t->ScratchTop = t->Scratch;
    if (r + Count > REGS) {
        Fail(t, SH_BIG);
        return 0;
    }
    return r;
}

/* ---- constants ---- */

static U32 ConstPlace(TR *t, U32 From, const U32 *Num)
{
    SH_PROGRAM *p = t->P;
    U32 i, k;

    if (Num) {                          /* the same numbers only once */
        for (i = 0; i < p->Consts; i++) {
            if (p->Const[i].From == SH_CONST_NUM) {
                for (k = 0; k < 4 && p->Const[i].Num[k] == Num[k]; k++) {
                }
                if (k == 4)
                    return i;
            }
        }
    }
    if (p->Consts >= SH_MAX_CONST) {
        Fail(t, SH_BIG);
        return 0;
    }
    i = p->Consts++;
    p->Const[i].From = (unsigned short)(Num ? SH_CONST_NUM : From);
    for (k = 0; k < 4; k++)
        p->Const[i].Num[k] = Num ? Num[k] : 0;
    return i;
}

static U32 ConstOf(TR *t, U32 N)
{
    if (N >= 256) {
        Fail(t, SH_BAD);
        return 0;
    }
    if (t->Relative)
        return N;                       /* all of them, at their own places */
    if (t->Where[N] == 0xFFFF)
        t->Where[N] = (unsigned short)ConstPlace(t, N, t->Defd[N] ? t->DefVal[N] : 0);
    return t->Where[N];
}

/* a fixed number */
static SRC Num(TR *t, float V)
{
    SH_PROGRAM *p = t->P;
    union { float F; U32 U; } v;
    SRC s = {0, F_CONST, 0, 0};
    U32 i, k, four[4];

    v.F = V;
    for (i = 0; i < p->Consts; i++) {
        for (k = 0; k < 4 && p->Const[i].From == SH_CONST_NUM; k++) {
            if (p->Const[i].Num[k] == v.U) {
                s.Num = (unsigned short)(4 * i + k);
                return s;
            }
        }
    }
    for (k = 0; k < 4; k++)
        four[k] = v.U;
    s.Num = (unsigned short)(4 * ConstPlace(t, 0, four));
    return s;
}

/* ---- single instructions with the chip's rules for their sources ---- */

/* a source that has to be a plain register */
static SRC InReg(TR *t, SRC s)
{
    U32 r;

    if (s.File == F_REG && !s.Abs && !s.Neg)
        return s;
    r = Some(t, 1);
    if (s.Abs || s.Neg) {
        INS *i = Put(t, I_ABSNEG, r);

        i->N = 1;
        i->S[0] = s;
    } else {
        INS *i = Put(t, I_MOV, r);

        i->N = 1;
        i->S[0] = s;
    }
    return Reg(r);
}

static SRC NoConst(TR *t, SRC s)
{
    return s.File == F_CONST ? InReg(t, s) : s;
}

static INS *Two(TR *t, U32 Op, U32 Dst, SRC a, SRC b)
{
    INS *i;

    if (a.File == F_CONST && b.File == F_CONST)     /* only one constant per instruction */
        b = InReg(t, b);
    i = Put(t, Op, Dst);
    i->N = 2;
    i->S[0] = a;
    i->S[1] = b;
    return i;
}

static INS *One(TR *t, U32 Op, U32 Dst, SRC a)
{
    INS *i;

    if (KIND(Op) == 4)
        a = NoConst(t, a);
    i = Put(t, Op, Dst);
    i->N = 1;
    i->S[0] = a;
    return i;
}

/* a * b + c; the second source can only be a register, none can be an absolute value */
static INS *Mad(TR *t, U32 Dst, SRC a, SRC b, SRC c)
{
    INS *i;

    if (a.Abs)
        a = InReg(t, a);
    if (b.Abs)
        b = InReg(t, b);
    if (c.Abs)
        c = InReg(t, c);
    if (b.File != F_REG) {
        SRC x = a;

        a = b;
        b = x;
    }
    if (b.File != F_REG)
        b = InReg(t, b);
    if (a.File == F_CONST && c.File == F_CONST)
        c = InReg(t, c);
    i = Put(t, I_MAD, Dst);
    i->N = 3;
    i->S[0] = a;
    i->S[1] = b;
    i->S[2] = c;
    return i;
}

/* Cond (0 or not) ? a : b */
static INS *Sel(TR *t, U32 Dst, SRC Cond, SRC a, SRC b)
{
    INS *i;

    a = a.Neg || a.Abs ? InReg(t, a) : a;
    b = b.Neg || b.Abs ? InReg(t, b) : b;
    if (a.File == F_CONST && b.File == F_CONST)
        b = InReg(t, b);
    i = Put(t, I_SEL, Dst);
    i->N = 3;
    i->S[0] = a;
    i->S[1] = Cond;
    i->S[2] = b;
    return i;
}

static SRC Cmp(TR *t, U32 Cond, SRC a, SRC b)
{
    U32 r = Some(t, 1);

    Two(t, I_CMPS, r, a, b)->Cond = (unsigned char)Cond;
    return Reg(r);
}

static SRC Zero0(void)
{
    SRC s = {0, F_INT, 0, 0};

    return s;
}

static SRC Tmp2(TR *t, U32 Op, SRC a, SRC b)
{
    U32 r = Some(t, 1);

    Two(t, Op, r, a, b);
    return Reg(r);
}

static SRC Tmp1(TR *t, U32 Op, SRC a)
{
    U32 r = Some(t, 1);

    One(t, Op, r, a);
    return Reg(r);
}

static SRC TmpMad(TR *t, SRC a, SRC b, SRC c)
{
    U32 r = Some(t, 1);

    Mad(t, r, a, b, c);
    return Reg(r);
}

/* ---- reading Direct3D's program ---- */

#define TYPE(tok)   (((tok) >> 28 & 7) | ((tok) >> 8 & 0x18))
#define INDEX(tok)  ((tok) & 0x7FF)

enum { R_TEMP, R_INPUT, R_CONST, R_ADDR, R_RAST, R_ATTR, R_TEXOUT, R_INTC, R_COLOUT, R_DEPTH, R_SAMPLER, R_BOOLC = 14, R_LOOP };

typedef struct _ARG {                   /* a source with four components */
    SRC S[4];
} ARG;

static U32 Group(TR *t, unsigned char *Slot)
{
    if (*Slot == SH_NONE) {
        if (t->Next + 4 > REGS) {
            Fail(t, SH_BIG);
            return 0;
        }
        *Slot = (unsigned char)t->Next;
        t->Next += 4;
    }
    return *Slot;
}

/* the source at *At, only the components in Need are looked at; moves on */
static ARG Source(TR *t, U32 *At, U32 Need)
{
    const U32 tok = t->T[(*At)++], type = TYPE(tok), n = INDEX(tok), mod = tok >> 24 & 15;
    U32 k, base = 0, file = F_REG, rel = tok >> 13 & 1;
    SRC idx = Reg(0);
    ARG a;

    Zero(&a, sizeof(a));
    if (!(tok & 0x80000000u) || (mod > 1 && mod != 11 && mod != 12)) {
        Fail(t, SH_BAD);
        return a;
    }
    if (rel) {                          /* c[n + a0.x]: the next word names the index */
        const U32 r = t->T[(*At)++];

        if (type != R_CONST || TYPE(r) != R_ADDR || t->Pixel || t->Addr == SH_NONE) {
            Fail(t, SH_BAD);
            return a;
        }
        idx = Reg(t->Addr + (r >> 16 & 3));
    }
    switch (type) {
    case R_TEMP:
        if (n >= 32) {
            Fail(t, SH_BAD);
            return a;
        }
        base = Group(t, &t->Temp[n]);
        break;
    case R_INPUT:
        if (n >= 16 || t->In[n] == SH_NONE) {
            Fail(t, SH_BAD);
            return a;
        }
        base = t->In[n];
        break;
    case R_ADDR:                        /* pixel program: texture coordinates */
        if (!t->Pixel || n >= 8 || t->Tex[n] == SH_NONE) {
            Fail(t, SH_BAD);
            return a;
        }
        base = t->Tex[n];
        break;
    case R_CONST:
        file = F_CONST;
        base = 4 * ConstOf(t, n);
        break;
    default:
        Fail(t, SH_LATER);
        return a;
    }
    for (k = 0; k < 4; k++) {
        const U32 c = tok >> (16 + 2 * k) & 3;
        SRC s = {0, 0, 0, 0};

        if (!(Need >> k & 1))
            continue;
        s.File = (unsigned char)file;
        s.Num = (unsigned short)(base + c);
        if (rel) {                      /* a0.x = 4 * (n + index); it needs a half register on the way */
            U32 f = Some(t, 1), d = Some(t, 1);
            INS *i;

            Mad(t, f, idx, Num(t, 4.0f), Num(t, 4.0f * (float)n));
            One(t, I_F2S, 0, Reg(f));
            Put(t, I_ADDR, A0);
            i = Put(t, I_MOVREL, d);
            i->Imm = c;
            s = Reg(d);
        }
        s.Neg = mod == 1 || mod == 12;
        s.Abs = mod == 11 || mod == 12;
        a.S[k] = s;
    }
    return a;
}

typedef struct _DEST {
    U32 Base, Mask, Sat;
    U32 T[4];                           /* where the results go first */
    int Move;                           /* ... and have to be moved from */
} DEST;

/* does one of the sources from word At to End read register Tok's? */
static int Reads(const TR *t, U32 At, U32 End, U32 Tok)
{
    for (; At < End; At++) {
        if (TYPE(t->T[At]) == TYPE(Tok) && INDEX(t->T[At]) == INDEX(Tok))
            return 1;
    }
    return 0;
}

static DEST Dest(TR *t, U32 *At, U32 End)
{
    const U32 tok = t->T[(*At)++], type = TYPE(tok), n = INDEX(tok);
    DEST d;
    U32 k;

    Zero(&d, sizeof(d));
    d.Mask = tok >> 16 & 15;
    d.Sat = tok >> 20 & 1;
    if (!(tok & 0x80000000u) || (tok >> 13 & 1) || (tok >> 24 & 15) != 0 || d.Mask == 0) {
        Fail(t, SH_BAD);
        return d;
    }
    if (type == R_TEMP && n < 32) {
        d.Base = Group(t, &t->Temp[n]);
    } else if (!t->Pixel && type == R_RAST && n < 3) {
        d.Base = Group(t, &t->Out[n]);              /* position, fog, point size */
    } else if (!t->Pixel && type == R_ATTR && n < 2) {
        d.Base = Group(t, &t->Out[4 + n]);
    } else if (!t->Pixel && type == R_TEXOUT && n < 8) {
        d.Base = Group(t, &t->Out[8 + n]);
    } else if (!t->Pixel && type == R_ADDR && n == 0) {
        d.Base = Group(t, &t->Addr);
    } else if (t->Pixel && type == R_COLOUT && n < 4) {
        d.Base = Group(t, &t->Out[n]);
    } else if (t->Pixel && type == R_DEPTH && n == 0) {
        d.Base = Group(t, &t->Out[4]);
    } else {
        Fail(t, SH_BAD);
        return d;
    }
    d.Move = d.Sat || (type == R_TEMP && Reads(t, *At, End, tok));
    k = d.Move ? Some(t, 4) : d.Base;
    d.T[0] = k;
    d.T[1] = k + 1;
    d.T[2] = k + 2;
    d.T[3] = k + 3;
    return d;
}

static void Done(TR *t, const DEST *d)
{
    U32 k;

    if (!d->Move)
        return;
    for (k = 0; k < 4; k++) {
        if (!(d->Mask >> k & 1))
            continue;
        if (d->Sat)
            Two(t, I_MAX, d->Base + k, Reg(d->T[k]), Reg(d->T[k]))->Sat = 1;
        else
            One(t, I_MOV, d->Base + k, Reg(d->T[k]));
    }
}

/* the same number into all components */
static void Spread(TR *t, const DEST *d, SRC v)
{
    U32 k;

    for (k = 0; k < 4; k++) {
        if (d->Mask >> k & 1)
            One(t, v.Neg || v.Abs ? I_ABSNEG : I_MOV, d->T[k], v);
    }
}

static SRC Dot(TR *t, const ARG *a, const ARG *b, U32 N)
{
    SRC r = Tmp2(t, I_MUL, a->S[0], b->S[0]);
    U32 k;

    for (k = 1; k < N; k++)
        r = TmpMad(t, a->S[k], b->S[k], r);
    return r;
}

/* the exponent function of a clamped product: a to the power of b, a >= 0 */
static SRC Power(TR *t, SRC a, SRC b)
{
    return Tmp1(t, I_EXP2, Tmp2(t, I_MUL, Tmp1(t, I_LOG2, a), b));
}

/* ---- declarations: a first look through the whole program ---- */

static U32 Length(const TR *t, U32 At)      /* words after the one that names the instruction */
{
    const U32 tok = t->T[At];

    return (tok & 0xFFFF) == 0xFFFE ? tok >> 16 & 0x7FFF : tok >> 24 & 15;
}

static void Declare(TR *t)
{
    SH_PROGRAM *p = t->P;
    U32 at, k, usage[16], ps_t = 0, ps_v = 0;

    for (at = 1; at < t->Words && t->T[at] != 0xFFFF; at += 1 + Length(t, at)) {
        const U32 op = t->T[at] & 0xFFFF, len = Length(t, at);

        if (at + len >= t->Words) {
            Fail(t, SH_BAD);
            return;
        }
        if (op == 0xFFFE)
            continue;
        if (op == 81) {                 /* def c#, 4 numbers */
            const U32 n = INDEX(t->T[at + 1]);

            if (len != 5 || TYPE(t->T[at + 1]) != R_CONST || n >= 256) {
                Fail(t, SH_BAD);
                return;
            }
            t->Defd[n] = 1;
            for (k = 0; k < 4; k++)
                t->DefVal[n][k] = t->T[at + 2 + k];
        } else if (op == 31) {          /* dcl */
            const U32 what = t->T[at + 1], reg = t->T[at + 2], n = INDEX(reg);

            if (len != 2) {
                Fail(t, SH_BAD);
                return;
            }
            if (TYPE(reg) == R_SAMPLER && t->Pixel && n < 16) {
                p->SamplerKind[n] = (unsigned char)(what >> 27 & 15);
            } else if (TYPE(reg) == R_INPUT && n < 16) {
                t->In[n] = 0;
                usage[n] = what;
                ps_v |= 1u << n;
            } else if (TYPE(reg) == R_ADDR && t->Pixel && n < 8) {
                t->Tex[n] = 0;
                ps_t |= 1u << n;
            } else {
                Fail(t, SH_BAD);
                return;
            }
        } else if (!t->Pixel || op != 0) {
            /* which components of the inputs are read, and is a constant chosen by an index? */
            for (k = at + 1; k <= at + len; k++) {
                const U32 s = t->T[k];

                if (!(s & 0x80000000u))
                    continue;
                if (TYPE(s) == R_CONST && (s >> 13 & 1))
                    t->Relative = 1;
                if (k == at + 1 && op != 65)        /* the target; only texkill reads there */
                    continue;
                {
                    U32 c, m = 0;

                    if (op == 65) {
                        m = 7;
                    } else if (op == 66) {          /* texld: three coordinates and w, in their order */
                        m = 15;
                    } else {
                        for (c = 0; c < 4; c++)
                            m |= 1u << (s >> (16 + 2 * c) & 3);
                    }
                    if (TYPE(s) == R_INPUT && INDEX(s) < 16)
                        t->Read[INDEX(s)] |= (unsigned char)m;
                    if (TYPE(s) == R_ADDR && INDEX(s) < 8)
                        t->ReadT[INDEX(s)] |= (unsigned char)m;
                }
            }
        }
    }
    if (at >= t->Words) {
        Fail(t, SH_BAD);
        return;
    }
    if (!t->Pixel) {
        for (k = 0; k < 16; k++) {
            if (t->In[k] == SH_NONE)
                continue;
            t->In[k] = SH_NONE;
            p->Input[p->Inputs].Usage = (unsigned char)(usage[k] & 31);
            p->Input[p->Inputs].Index = (unsigned char)(usage[k] >> 16 & 15);
            p->Input[p->Inputs].Reg = (unsigned char)Group(t, &t->In[k]);
            p->Inputs++;
        }
        return;
    }
    /* pixel program: r0.xy holds the place inside the triangle; everything that is read is worked out at the start */
    t->Next = 4;
    for (k = 0; k < 10; k++) {
        const int tex = k < 8;
        const U32 n = tex ? k : k - 8;
        const U32 m = !((tex ? ps_t : ps_v) >> n & 1) ? 0 : tex ? t->ReadT[n] : t->Read[n];
        unsigned char *slot = tex ? &t->Tex[n] : &t->In[n];
        U32 c, r;

        if (*slot != SH_NONE)
            *slot = SH_NONE;
        else
            continue;
        r = Group(t, slot);
        if (m == 0)
            continue;
        p->Link[tex ? SH_LINK_TEX(n) : SH_LINK_COL(n)] = (unsigned char)p->LinkSize;
        p->LinkMask[tex ? SH_LINK_TEX(n) : SH_LINK_COL(n)] = (unsigned char)m;
        for (c = 0; c < 4; c++) {
            INS *i;

            if (!(m >> c & 1))
                continue;
            i = Put(t, I_BARY, r + c);
            i->N = 2;
            i->S[0].File = F_INT;
            i->S[0].Num = (unsigned short)p->LinkSize++;
            i->S[1] = Reg(0);
        }
    }
    for (k = t->N; k-- > 0;) {
        if (t->I[k].Op == I_BARY) {
            t->I[k].Last = 1;           /* (ei): the chip may forget the corners' values after this one */
            break;
        }
    }
}

/* ---- one instruction of Direct3D ---- */

static const unsigned char g_Sources[96] = {    /* how many sources, + 1; 0 = not known here */
    [0] = 1, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3, [12] = 3, [13] = 3,
    [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3, [23] = 3, [24] = 3, [32] = 3, [33] = 3,
    [34] = 2, [35] = 2, [36] = 2, [37] = 2, [46] = 2, [78] = 2, [79] = 2, [88] = 4, [90] = 4,
};

static ARG Row(TR *t, U32 Tok, U32 Add)         /* row Add of the matrix that starts at Tok */
{
    U32 save[1], at = 0;
    const U32 *keep = t->T;
    ARG a;

    save[0] = Tok + Add;
    t->T = save;
    a = Source(t, &at, 15);
    t->T = keep;
    return a;
}

static void Translate(TR *t, U32 At)
{
    const U32 op = t->T[At] & 0xFFFF, len = Length(t, At), end = At + 1 + len;
    U32 at = At + 1, k, need;
    ARG a, b, c;
    DEST d;
    SRC v;

    t->Scratch = 0;
    if (op == 0 || op == 31 || op == 81 || op == 0xFFFE)
        return;
    if (op == 65) {                     /* texkill: no pixel if x, y or z is below 0 */
        const U32 tok = t->T[at], n = INDEX(tok), mask = tok >> 16 & 7;
        U32 base;

        if (!t->Pixel || len != 1 || !((TYPE(tok) == R_TEMP && n < 32) || (TYPE(tok) == R_ADDR && n < 8 && t->Tex[n] != SH_NONE))) {
            Fail(t, SH_BAD);
            return;
        }
        base = TYPE(tok) == R_TEMP ? Group(t, &t->Temp[n]) : t->Tex[n];
        for (k = 0; k < 3; k++) {
            if (!(mask >> k & 1))
                continue;
            Two(t, I_CMPS, P0, Reg(base + k), Zero0())->Cond = C_LT;
            Put(t, I_KILL, SH_NONE)->N = 0;
        }
        t->P->Kills = 1;
        return;
    }
    if (op == 66) {                     /* texld dst, coordinates, sampler */
        const U32 how = t->T[At] >> 16 & 0xFF, s = len == 3 ? t->T[At + 3] : 0, n = INDEX(s);
        const U32 kind = n < 16 ? t->P->SamplerKind[n] : 0, coords = kind == 2 ? 2 : 3;
        U32 r;
        INS *i;

        if (!t->Pixel || len != 3 || TYPE(s) != R_SAMPLER || kind < 2 || kind > 4 || how > 2) {
            Fail(t, SH_BAD);
            return;
        }
        if ((s >> 16 & 0xFF) != 0xE4) {
            Fail(t, SH_LATER);
            return;
        }
        d = Dest(t, &at, at + 1);       /* the chip reads everything before it writes */
        if (d.Mask != 15) {
            Fail(t, SH_LATER);
            return;
        }
        a = Source(t, &at, how ? 15 : coords == 3 ? 7 : 3);
        if (at != end - 1) {            /* the sampler is the last word */
            Fail(t, SH_BAD);
            return;
        }
        if (how == 1) {                 /* divided by w */
            v = Tmp1(t, I_RCP, a.S[3]);
            r = Some(t, 4);
            for (k = 0; k < coords; k++)
                Two(t, I_MUL, r + k, a.S[k], v);
        } else {
            r = a.S[0].Num;
            for (k = 0; k < coords; k++) {
                if (a.S[k].File != F_REG || a.S[k].Neg || a.S[k].Abs || a.S[k].Num != r + k)
                    break;
            }
            if (k < coords || (r & 3) + coords > 4) {
                r = Some(t, 4);
                for (k = 0; k < coords; k++)
                    One(t, a.S[k].Neg || a.S[k].Abs ? I_ABSNEG : I_MOV, r + k, a.S[k]);
            }
        }
        if (how == 2)
            v = InReg(t, a.S[3]);
        i = Put(t, how == 2 ? I_SAMB : I_SAM, d.T[0]);
        i->Mask = 15;
        i->N = (unsigned char)(how == 2 ? 2 : 1);
        i->S[0] = Reg(r);
        if (how == 2)
            i->S[1] = v;
        i->Three = coords == 3;
        i->Samp = (unsigned char)n;
        t->P->Samplers |= 1u << n;
        Done(t, &d);
        return;
    }
    if (op >= 96 || g_Sources[op] == 0) {
        Fail(t, op >= 25 && op <= 48 ? SH_LATER : SH_BAD);
        return;
    }
    if (len < g_Sources[op]) {
        Fail(t, SH_BAD);
        return;
    }
    d = Dest(t, &at, end);
    if (t->Err)
        return;
    /* most instructions need the components that they write */
    need = d.Mask;
    switch (op) {
    case 8: need = 7; break;                        /* dp3 */
    case 9: need = 15; break;                       /* dp4 */
    case 6: case 7: case 14: case 15: case 32: case 37: case 78: case 79: need = 1; break;      /* one number */
    case 16: case 17: case 36: need = 15; break;    /* lit, dst, nrm */
    case 33: need = 7; break;                       /* crs */
    case 90: need = 3; break;                       /* dp2add */
    default: break;
    }
    if (op >= 20 && op <= 24) {         /* matrix: rows in constants or registers that follow each other */
        const U32 n = op == 20 || op == 21 ? 4 : 3, rows = op == 20 || op == 22 ? 4 : op == 24 ? 2 : 3;
        U32 tok;

        a = Source(t, &at, n == 4 ? 15 : 7);
        tok = t->T[at];
        if ((tok >> 13 & 1) || at + 1 != end) {
            Fail(t, SH_LATER);
            return;
        }
        d.Move = 1;                     /* a row can lie in the target itself */
        if (d.T[0] == d.Base)
            d.T[0] = Some(t, 4);
        for (k = 1; k < 4; k++)
            d.T[k] = d.T[0] + k;
        for (k = 0; k < rows; k++) {
            if (!(d.Mask >> k & 1))
                continue;
            b = Row(t, tok, k);
            One(t, I_MOV, d.T[k], Dot(t, &a, &b, n));
        }
        d.Mask &= (1u << rows) - 1;
        Done(t, &d);
        return;
    }
    Zero(&a, sizeof(a));
    Zero(&b, sizeof(b));
    Zero(&c, sizeof(c));
    if (g_Sources[op] > 1)
        a = Source(t, &at, need);
    if (g_Sources[op] > 2)
        b = Source(t, &at, need);
    if (g_Sources[op] > 3)
        c = Source(t, &at, op == 90 ? 1 : need);
    if (at != end && !(op == 37 && len == 4))       /* sincos may bring two constants that this chip does not need */
        Fail(t, SH_BAD);
    if (t->Err)
        return;
    switch (op) {
    case 6:                             /* rcp */
        Spread(t, &d, Tmp1(t, I_RCP, a.S[0]));
        break;
    case 7:                             /* rsq, of the absolute value */
        Spread(t, &d, Tmp1(t, I_RSQ, Abs(a.S[0])));
        break;
    case 14: case 78:                   /* exp */
        Spread(t, &d, Tmp1(t, I_EXP2, a.S[0]));
        break;
    case 15: case 79:                   /* log, of the absolute value */
        Spread(t, &d, Tmp1(t, I_LOG2, Abs(a.S[0])));
        break;
    case 8:
        Spread(t, &d, Dot(t, &a, &b, 3));
        break;
    case 9:
        Spread(t, &d, Dot(t, &a, &b, 4));
        break;
    case 90:                            /* dp2add */
        v = Tmp2(t, I_MUL, a.S[0], b.S[0]);
        v = TmpMad(t, a.S[1], b.S[1], v);
        Spread(t, &d, Tmp2(t, I_ADD, v, c.S[0]));
        break;
    case 32:                            /* pow, of the absolute value */
        Spread(t, &d, Power(t, Abs(a.S[0]), b.S[0]));
        break;
    case 36:                            /* nrm */
        v = Tmp1(t, I_RSQ, Dot(t, &a, &a, 3));
        for (k = 0; k < 4; k++) {
            if (d.Mask >> k & 1)
                Two(t, I_MUL, d.T[k], a.S[k], v);
        }
        break;
    case 37: {                          /* sincos: x = cos, y = sin; first into -pi..pi */
        v = TmpMad(t, a.S[0], Num(t, 0.15915494f), Num(t, 0.5f));
        v = Tmp2(t, I_ADD, v, Neg(Tmp1(t, I_FLOOR, v)));
        v = TmpMad(t, v, Num(t, 6.2831853f), Num(t, -3.1415927f));
        if (d.Mask & 1)
            One(t, I_COS, d.T[0], v);
        if (d.Mask & 2)
            One(t, I_SIN, d.T[1], v);
        d.Mask &= 3;
        break;
    }
    case 16: {                          /* lit */
        SRC y = Tmp2(t, I_MAX, a.S[1], Zero0()), e, one = Num(t, 1.0f);

        if (d.Mask & 1)
            One(t, I_MOV, d.T[0], one);
        if (d.Mask & 2)
            Two(t, I_MAX, d.T[1], a.S[0], Zero0());
        if (d.Mask & 4) {
            e = Tmp2(t, I_MIN, a.S[3], Num(t, 127.9961f));
            e = Tmp2(t, I_MAX, e, Num(t, -127.9961f));
            e = Power(t, y, e);
            v = Reg(Some(t, 1));
            Sel(t, v.Num, Cmp(t, C_GT, y, Zero0()), e, Num(t, 0.0f));
            Sel(t, d.T[2], Cmp(t, C_GT, a.S[0], Zero0()), v, Num(t, 0.0f));
        }
        if (d.Mask & 8)
            One(t, I_MOV, d.T[3], one);
        break;
    }
    case 17:                            /* dst */
        if (d.Mask & 1)
            One(t, I_MOV, d.T[0], Num(t, 1.0f));
        if (d.Mask & 2)
            Two(t, I_MUL, d.T[1], a.S[1], b.S[1]);
        if (d.Mask & 4)
            One(t, a.S[2].Neg || a.S[2].Abs ? I_ABSNEG : I_MOV, d.T[2], a.S[2]);
        if (d.Mask & 8)
            One(t, b.S[3].Neg || b.S[3].Abs ? I_ABSNEG : I_MOV, d.T[3], b.S[3]);
        break;
    case 33:                            /* crs */
        for (k = 0; k < 3; k++) {
            const U32 p = (k + 1) % 3, q = (k + 2) % 3;

            if (d.Mask >> k & 1)
                Mad(t, d.T[k], a.S[p], b.S[q], Neg(Tmp2(t, I_MUL, a.S[q], b.S[p])));
        }
        d.Mask &= 7;
        break;
    default:
        for (k = 0; k < 4; k++) {
            const SRC x = a.S[k], y = b.S[k], z = c.S[k];
            const U32 to = d.T[k];

            if (!(d.Mask >> k & 1))
                continue;
            switch (op) {
            case 1:                     /* mov */
                One(t, x.Neg || x.Abs ? I_ABSNEG : I_MOV, to, x);
                break;
            case 35:                    /* abs */
                One(t, I_ABSNEG, to, Abs(x));
                break;
            case 2:                     /* add */
                Two(t, I_ADD, to, x, y);
                break;
            case 3:                     /* sub */
                Two(t, I_ADD, to, x, Neg(y));
                break;
            case 4:                     /* mad */
                Mad(t, to, x, y, z);
                break;
            case 5:                     /* mul */
                Two(t, I_MUL, to, x, y);
                break;
            case 10:                    /* min */
                Two(t, I_MIN, to, x, y);
                break;
            case 11:                    /* max */
                Two(t, I_MAX, to, x, y);
                break;
            case 12:                    /* slt: 1 if smaller, else 0 */
                One(t, I_U2F, to, Cmp(t, C_LT, x, y));
                break;
            case 13:                    /* sge */
                One(t, I_U2F, to, Cmp(t, C_GE, x, y));
                break;
            case 18:                    /* lrp: x * (y - z) + z */
                Mad(t, to, x, Tmp2(t, I_ADD, y, Neg(z)), z);
                break;
            case 19:                    /* frc */
                Two(t, I_ADD, to, x, Neg(Tmp1(t, I_FLOOR, x)));
                break;
            case 34:                    /* sgn */
                One(t, I_SIGN, to, x);
                break;
            case 46:                    /* mova: to the nearest whole number */
                One(t, I_RNDNE, to, x);
                break;
            case 88:                    /* cmp: x >= 0 ? y : z */
                Sel(t, to, Cmp(t, C_GE, x, Zero0()), y, z);
                break;
            default:
                Fail(t, SH_BAD);
                return;
            }
        }
        break;
    }
    Done(t, &d);
}

/* ---- waiting times, flags and the final words ---- */

typedef struct _WAIT {
    int           Ready[256];           /* cycle from which a normal instruction may read the number; -1000 = long ago */
    unsigned char Ss[256], Sy[256];     /* result of a slow instruction (cat4 / cat5) still on its way */
    unsigned char Used[256];            /* a slow instruction may still read it */
    int           Now;
} WAIT;

static U32 Src2(const SRC *s)           /* source of cat2 and cat4, 16 bits */
{
    U32 w = s->Num;

    if (s->File == F_CONST)
        w |= 2u << 11;
    else if (s->File == F_INT)
        w |= 4u << 11;
    return w | (U32)s->Neg << 14 | (U32)s->Abs << 15;
}

static U32 Src3(const SRC *s)           /* first and third source of cat3, 13 bits */
{
    return s->Num | (s->File == F_CONST ? 1u << 12 : 0);
}

static U64 Encode(const INS *i)
{
    U64 lo = 0, hi = 0;

    switch (KIND(i->Op)) {
    case 0:
        hi = (U64)(i->Op & 15) << 23;
        if (i->Op == I_NOP)
            hi |= (U64)i->Imm << 8;
        break;
    case 1:
        hi = 1u << 29 | i->Dst;
        switch (i->Op) {
        case I_MOV:                     /* number -> number, all 32 bits */
            lo = i->S[0].Num;
            hi |= 1u << 14 | 1u << 18 | (i->S[0].File == F_CONST ? 1u << 21 : 0);
            break;
        case I_U2F:                     /* whole number -> number */
            lo = i->S[0].Num;
            hi |= 1u << 14 | 3u << 18;
            break;
        case I_F2S:                     /* number -> short whole number in a half register */
            lo = i->S[0].Num;
            hi |= 4u << 14 | 1u << 18;
            break;
        case I_ADDR:                    /* hr0.x -> a0.x */
            hi |= 4u << 14 | 4u << 18;
            break;
        case I_MOVREL:                  /* c<a0.x + n> */
            lo = i->Imm | 1u << 10 | 1u << 11;
            hi |= 1u << 14 | 1u << 18;
            break;
        default:
            break;
        }
        break;
    case 2:
        lo = Src2(&i->S[0]);
        if (i->N > 1)
            lo |= (U64)Src2(&i->S[1]) << 16;
        hi = 2u << 29 | 1u << 20 | (U32)(i->Op & 63) << 21 | i->Dst | (U32)i->Sat << 10 | (U32)i->Cond << 16 | (U32)i->Last << 15;
        break;
    case 3:
        lo = Src3(&i->S[0]) | (U64)i->S[0].Neg << 14 | (U64)Src3(&i->S[2]) << 16 | (U64)i->S[1].Neg << 30 | (U64)i->S[2].Neg << 31;
        hi = 3u << 29 | (U32)(i->Op & 15) << 23 | (U32)i->S[1].Num << 15 | i->Dst | (U32)i->Sat << 10;
        break;
    case 4:
        lo = Src2(&i->S[0]);
        hi = 4u << 29 | 1u << 20 | (U32)(i->Op & 63) << 21 | i->Dst;
        break;
    default:
        lo = 1 | (U64)i->S[0].Num << 1 | (i->N > 1 ? (U64)i->S[1].Num << 9 : 0) | (U64)i->Samp << 21 | (U64)i->Samp << 25;
        hi = 5u << 29 | (U32)(i->Op & 31) << 22 | (U32)i->Three << 16 | 1u << 12 | (U32)i->Mask << 8 | i->Dst;
        break;
    }
    return hi << 32 | lo;
}

static void Emit(TR *t, U64 Word)
{
    if (t->P->Count >= SH_MAX_CODE - 8) {
        Fail(t, SH_BIG);
        return;
    }
    t->P->Code[t->P->Count++] = Word;
}

#define SS (1ull << 44)
#define SY (1ull << 60)
#define HALF0 255                       /* our place for hr0.x in the tables */

static void Finish(TR *t)
{
    WAIT w;
    U32 n, k, top = 0;

    Zero(&w, sizeof(w));
    for (k = 0; k < 256; k++)
        w.Ready[k] = -1000;
    for (n = 0; n < t->N; n++) {
        INS *i = &t->I[n];
        const U32 kind = KIND(i->Op);
        U32 src[8], srcs = 0, dst[4], dsts = 0, wait = 0, end = i->Op == I_END;
        U64 flags = 0;

        /* what does it read and write? */
        for (k = 0; k < i->N; k++) {
            if (i->S[k].File == F_REG)
                src[srcs++] = i->S[k].Num;
        }
        if (i->Op == I_BARY)
            src[srcs++] = 1;            /* r0.xy */
        if (kind == 5) {
            src[srcs++] = i->S[0].Num + 1u;
            if (i->Three)
                src[srcs++] = i->S[0].Num + 2u;
        }
        if (i->Op == I_ADDR)
            src[srcs++] = HALF0;
        if (i->Op == I_MOVREL)
            src[srcs++] = A0;
        if (i->Op == I_KILL)
            src[srcs++] = P0;
        if (i->Op == I_F2S) {
            dst[dsts++] = HALF0;
        } else if (kind == 5) {
            for (k = 0; k < 4; k++)
                dst[dsts++] = i->Dst + k;
        } else if (kind != 0) {
            dst[dsts++] = i->Dst;
        }
        for (k = 0; k < srcs; k++) {
            int gap = kind == 0 || kind >= 4 ? 6 : 3, ready;

            if (w.Ss[src[k]])
                flags |= SS;
            if (w.Sy[src[k]])
                flags |= SY;
            if (src[k] == A0 || src[k] == P0)
                gap = 6;
            else if (kind == 3 && i->S[2].File == F_REG && src[k] == i->S[2].Num &&
                     !(i->S[0].File == F_REG && i->S[0].Num == src[k]) && i->S[1].Num != src[k] && i->Op == I_MAD)
                gap = 1;                /* the number that is added is read two cycles later */
            ready = w.Ready[src[k]] + gap;
            if (ready > w.Now + (int)wait)
                wait = (U32)(ready - w.Now);
        }
        for (k = 0; k < dsts; k++) {
            if (w.Ss[dst[k]] || w.Used[dst[k]])
                flags |= SS;
            if (w.Sy[dst[k]])
                flags |= SY;
        }
        if (end) {                      /* everything has to be there */
            for (k = 0; k < 256; k++)
                flags |= (w.Ss[k] ? SS : 0) | (w.Sy[k] ? SY : 0);
        }
        if (kind == 5 && (flags & SS)) {        /* texture reads cannot wait for the slow arithmetic themselves */
            Emit(t, SS);
            w.Now++;
            if (wait > 0)
                wait--;
            flags &= ~SS;
            Zero(w.Ss, sizeof(w.Ss));
            Zero(w.Used, sizeof(w.Used));
        }
        if (wait > 0) {
            INS nop;

            Zero(&nop, sizeof(nop));
            nop.Op = I_NOP;
            nop.Imm = wait - 1;
            Emit(t, Encode(&nop));
            w.Now += (int)wait;
        }
        if (flags & SS) {
            Zero(w.Ss, sizeof(w.Ss));
            Zero(w.Used, sizeof(w.Used));
        }
        if (flags & SY)
            Zero(w.Sy, sizeof(w.Sy));
        Emit(t, Encode(i) | flags);
        w.Now++;
        for (k = 0; k < srcs; k++) {
            if (kind >= 4)
                w.Used[src[k]] = 1;
            if (src[k] < REGS && src[k] > top)
                top = src[k];
        }
        for (k = 0; k < dsts; k++) {
            w.Ready[dst[k]] = kind >= 4 ? -1000 : w.Now - 1 + 1;
            w.Ss[dst[k]] = kind == 4;
            w.Sy[dst[k]] = kind == 5;
            if (dst[k] < REGS && dst[k] > top)
                top = dst[k];
        }
    }
    t->P->Regs = top / 4 + 1;
    for (k = 0; k < 4 || (t->P->Count & 3) != 0; k++)
        Emit(t, 0);
}

int ShTranslate(const unsigned int *Tokens, unsigned int Words, SH_PROGRAM *Out)
{
    static TR work;                     /* big; callers take turns */
    TR *t = &work;
    U32 at, k, top;

    Zero(t, sizeof(*t));
    Zero(Out, sizeof(*Out));
    t->T = Tokens;
    t->Words = Words;
    t->P = Out;
    if (Words < 2 || ((Tokens[0] & 0xFFFFFF00u) != 0xFFFE0200u && (Tokens[0] & 0xFFFFFF00u) != 0xFFFF0200u))
        return SH_BAD;
    t->Pixel = Tokens[0] >> 16 == 0xFFFF;
    for (k = 0; k < 32; k++)
        t->Temp[k] = SH_NONE;
    for (k = 0; k < 16; k++)
        t->In[k] = t->Out[k] = SH_NONE;
    for (k = 0; k < 8; k++)
        t->Tex[k] = SH_NONE;
    for (k = 0; k < 256; k++)
        t->Where[k] = 0xFFFF;
    for (k = 0; k < SH_LINKS; k++)
        Out->Link[k] = SH_NONE;
    for (k = 0; k < 4; k++)
        Out->Color[k] = SH_NONE;
    Out->Position = Out->PointSize = Out->Depth = SH_NONE;
    t->Addr = SH_NONE;
    Declare(t);
    if (t->Err)
        return t->Err;
    if (t->Relative) {
        for (k = 0; k < 256; k++)
            (void)ConstPlace(t, k, 0);
        for (k = 0; k < 256; k++) {
            if (t->Defd[k]) {
                Out->Const[k].From = SH_CONST_NUM;
                for (at = 0; at < 4; at++)
                    Out->Const[k].Num[at] = t->DefVal[k][at];
            }
        }
    }
    /* every register gets its place first, so that the scratch numbers can start after them */
    for (at = 1; Tokens[at] != 0xFFFF; at += 1 + Length(t, at)) {
        const U32 op = Tokens[at] & 0xFFFF, len = Length(t, at);

        if (op == 0xFFFE || op == 81 || op == 31)
            continue;
        for (k = at + 1; k <= at + len; k++) {
            const U32 s = Tokens[k], n = INDEX(s);

            if (!(s & 0x80000000u))
                continue;
            if (TYPE(s) == R_TEMP && n < 32)
                (void)Group(t, &t->Temp[n]);
            if (k != at + 1 || op == 65)
                continue;
            if (!t->Pixel && TYPE(s) == R_RAST && n < 3)
                (void)Group(t, &t->Out[n]);
            if (!t->Pixel && TYPE(s) == R_ATTR && n < 2)
                (void)Group(t, &t->Out[4 + n]);
            if (!t->Pixel && TYPE(s) == R_TEXOUT && n < 8)
                (void)Group(t, &t->Out[8 + n]);
            if (!t->Pixel && TYPE(s) == R_ADDR && n == 0)
                (void)Group(t, &t->Addr);
            if (t->Pixel && TYPE(s) == R_COLOUT && n < 4)
                (void)Group(t, &t->Out[n]);
            if (t->Pixel && TYPE(s) == R_DEPTH && n == 0)
                (void)Group(t, &t->Out[4]);
        }
    }
    t->ScratchBase = t->Next;
    for (at = 1; Tokens[at] != 0xFFFF && !t->Err; at += 1 + Length(t, at))
        Translate(t, at);
    if (t->Err)
        return t->Err;
    Put(t, I_END, SH_NONE)->N = 0;
    if (t->Pixel) {
        for (k = 0; k < 4; k++)
            Out->Color[k] = t->Out[k];
        Out->Depth = t->Out[4];
    } else {
        Out->Position = t->Out[0];
        Out->PointSize = t->Out[2];
        for (k = 0; k < 8; k++)
            Out->Link[SH_LINK_TEX(k)] = t->Out[8 + k];
        for (k = 0; k < 2; k++)
            Out->Link[SH_LINK_COL(k)] = t->Out[4 + k];
        Out->Link[SH_LINK_FOG] = t->Out[1];
    }
    Finish(t);
    /* results and inputs count as used registers too */
    top = t->Next / 4;
    if (Out->Regs < top)
        Out->Regs = top;
    Out->Half = t->Relative ? 1 : 0;
    return t->Err;
}
