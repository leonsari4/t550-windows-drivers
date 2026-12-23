/*
 * sm2.c - shader model 2 and 3 -> Adreno a3xx (see sm2.h)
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
    I_SAM = 0x503, I_SAMB = 0x504, I_SAML = 0x505, I_DSX = 0x50E, I_DSY = 0x50F
};
#define KIND(op) ((op) >> 8)
#define ALONE(op) ((op) == I_DSX || (op) == I_DSY)      /* one number in, one out; the rest of this kind reads neighbours and gives four */

enum { C_LT, C_LE, C_GT, C_GE, C_EQ, C_NE };

#define F_REG    0
#define F_CONST  1
#define F_INT    2                      /* small whole number in the instruction */

typedef struct _SRC {
    unsigned short Num;                 /* 4 * register + component, or the number */
    unsigned char  File, Neg, Abs;
} SRC;

typedef struct _INS {
    unsigned short Op, Dst;
    unsigned char  Mask;                /* number of results after Dst (cat5: bits) */
    unsigned char  Sat, Cond, N, Samp, Three, Last;
    U32            Imm;
    SRC            S[3];
} INS;

/* numbers while the program is made: there may be more of them than the chip has; Pack gives them their final places */
#define REGS     640
#define CHIPREGS 192                    /* 48 registers */
#define P0       (REGS + 0)             /* p0.x, the condition of kill */
#define A0       (REGS + 1)             /* a0.x, the index for constants */
#define HALF0    (REGS + 2)             /* hr0.x */
#define NUMS     (REGS + 8)
#define NOWHERE  0xFFFF
#define MAX_INS  4800
#define LEVELS   24                     /* most if and loops inside each other */

typedef struct _USE {                   /* what an instruction reads and writes */
    unsigned short Src[8], Dst[4];
    U32            Srcs, Dsts;
} USE;

typedef struct _TR {
    const U32  *T;
    U32         Words;
    SH_PROGRAM *P;
    int         Pixel, Err;
    INS         I[MAX_INS];
    U32         N;
    USE         Use[MAX_INS];           /* of I, as long as Known says so (UseOf) */
    unsigned char Known[MAX_INS];
    /* where Direct3D's registers live: first number of the group of four, NOWHERE = not yet */
    unsigned short Temp[32], In[16], Tex[8], Out[16], Addr, Pred, FogIn, Spot;
    U32         Fog;                    /* SH_FOG_* */
    const SH_STATE *State;              /* can be NULL */
    int         New;                    /* model 3: inputs and outputs have names, Out[n] is o#n */
    int         AnyIn;                  /* inputs are chosen by an index */
    unsigned short OutKey[16];          /* model 3: what o# means, NOWHERE = nothing */
    unsigned char ReadSpot;             /* components of the place on the screen that are read */
    U32         Next;                   /* next free group */
    U32         Scratch, ScratchTop;    /* numbers for one instruction, and the most ever used */
    U32         ScratchBase;
    /* constants */
    unsigned short Where[256];          /* constant of the program -> place, 0xFFFF = none */
    unsigned char  Defd[256];
    U32         DefVal[256][4];
    int         Relative;
    unsigned char Read[16], ReadT[8];   /* components of the inputs that are read (pixel program) */
    unsigned char Raw[REGS];            /* a number of r# can be infinite (Finite): 1 = it is a root as the chip gives it, 2 = it may be one */
    int         KeepRaw;                /* the current instruction can take such a one */
    /*
     * if, else and loops: the chip runs straight on.  Both branches are worked out, and a result only counts if its
     * branch is the right one: number Act is not 0 then.  Loops have a known number of rounds and are written out.
     */
    unsigned short Level[LEVELS], Act;  /* the group of each level: x = this branch is taken (loop: not left yet) */
    U32         Deep;
    struct {
        U32 Loop, Start, Rounds;        /* 0 = if; where the first round begins; rounds left */
        int Index, Step;                /* aL */
    } L[LEVELS];
    int         Cond;                   /* some condition decides about the current instruction */
    SRC         When[4];                /* ... this one, for every component */
    unsigned char DefdI[16], DefdB[16];
    int         DefI[16][4], DefB[16];
} TR;

static void Zero(void *P, unsigned long N)      /* volatile: no call of memset, which is not there */
{
    volatile unsigned char *b = P;

    if (((U64)b & 7) == 0) {
        for (; N >= 8; N -= 8, b += 8)
            *(volatile U64 *)b = 0;
    }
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
    i->Dst = (unsigned short)Dst;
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

/* place of an on/off constant that comes with the drawing: 4 times 1 or 0 */
static U32 BoolPlace(TR *t, U32 N)
{
    U32 i;

    for (i = 0; i < t->P->Consts; i++) {
        if (t->P->Const[i].From == SH_CONST_BOOL + N)
            return i;
    }
    return ConstPlace(t, SH_CONST_BOOL + N, 0);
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

/*
 * For Direct3D 9, 0 times anything is 0, and compilers count on it: a branch that is not taken is often multiplied by 0.
 * The chip follows the usual rules, 0 * infinite = no number, and a colour that is no number ends up as 0, see-through.
 * So nothing may become infinite: 1/0, 1/root of 0 and the logarithm of 0 are very large numbers instead, but not so
 * large that their square would not fit.  1/root is limited only when it is read, because the next instruction is mostly
 * 1/x: that is the root, and right without a limit.
 */
#define HUGE_NUM    1.1529215e18f       /* 2^60 */
#define TINY_NUM    8.6736174e-19f      /* 2^-60: added to a number above 2^-36 it changes nothing */

static SRC Finite(TR *t, SRC v)
{
    return Tmp2(t, I_MIN, v, Num(t, HUGE_NUM));
}

/* ---- reading Direct3D's program ---- */

#define TYPE(tok)   (((tok) >> 28 & 7) | ((tok) >> 8 & 0x18))
#define INDEX(tok)  ((tok) & 0x7FF)

enum { R_TEMP, R_INPUT, R_CONST, R_ADDR, R_RAST, R_ATTR, R_TEXOUT, R_INTC, R_COLOUT, R_DEPTH, R_SAMPLER, R_BOOLC = 14, R_LOOP, R_MISC = 17, R_PRED = 19 };

typedef struct _ARG {                   /* a source with four components */
    SRC S[4];
} ARG;

static U32 Group(TR *t, unsigned short *Slot)
{
    if (*Slot == NOWHERE) {
        if (t->Next + 4 > REGS) {
            Fail(t, SH_BIG);
            return 0;
        }
        *Slot = (unsigned short)t->Next;
        t->Next += 4;
    }
    return *Slot;
}

/* the source at *At, only the components in Need are looked at; moves on */
static ARG Source(TR *t, U32 *At, U32 Need)
{
    const U32 tok = t->T[(*At)++], type = TYPE(tok), mod = tok >> 24 & 15;
    U32 k, n = INDEX(tok), base = 0, file = F_REG, rel = tok >> 13 & 1, limited = NOWHERE;
    SRC idx = Reg(0), limit = Reg(0);
    ARG a;

    Zero(&a, sizeof(a));
    if (!(tok & 0x80000000u) || (mod > 1 && mod != 11 && mod != 12)) {
        Fail(t, SH_BAD);
        return a;
    }
    if (rel) {                          /* c[n + a0.x]: the next word names the index */
        const U32 r = t->T[(*At)++];

        if ((type == R_CONST || type == R_INPUT) && TYPE(r) == R_LOOP) {        /* aL is known: the loop is written out */
            for (k = t->Deep; k > 0 && !(t->L[k - 1].Loop == 2); k--) {
            }
            if (k == 0) {
                Fail(t, SH_BAD);
                return a;
            }
            n += (U32)t->L[k - 1].Index;
            rel = 0;
        } else if (type != R_CONST || TYPE(r) != R_ADDR || t->Pixel || t->Addr == NOWHERE) {
            Fail(t, SH_BAD);
            return a;
        } else {
            idx = Reg(t->Addr + (r >> 16 & 3));
        }
    }
    if (type == R_MISC && n == 1 && t->New && t->Pixel) {       /* vFace: above 0 = the front */
        for (k = 0; k < 4; k++) {
            if (!(Need >> k & 1))
                continue;
            a.S[k] = Num(t, t->State && t->State->Back ? -1.0f : 1.0f);
            a.S[k].Neg = mod == 1 || mod == 12;
            a.S[k].Abs = mod == 11 || mod == 12;
        }
        return a;
    }
    switch (type) {
    case R_MISC:                        /* vPos: where on the screen */
        if (n != 0 || t->Spot == NOWHERE) {
            Fail(t, SH_BAD);
            return a;
        }
        base = t->Spot;
        break;
    case R_TEMP:
        if (n >= 32) {
            Fail(t, SH_BAD);
            return a;
        }
        base = Group(t, &t->Temp[n]);
        break;
    case R_INPUT:
        if (n >= 16 || t->In[n] == NOWHERE) {
            Fail(t, SH_BAD);
            return a;
        }
        base = t->In[n];
        break;
    case R_ADDR:                        /* pixel program: texture coordinates */
        if (!t->Pixel || n >= 8 || t->Tex[n] == NOWHERE) {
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
        if (type == R_TEMP && t->Raw[s.Num] && !t->KeepRaw) {
            if (limited != s.Num) {
                limited = s.Num;
                limit = Finite(t, s);
            }
            s = limit;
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

/* is the instruction at hand one with a condition of its own, (p0)? The word after the target names it */
static void Condition(TR *t, U32 *At, U32 Predicated)
{
    U32 tok, k;

    t->Cond = t->Deep != 0;
    for (k = 0; k < 4; k++)
        t->When[k] = Reg(t->Act);
    if (!Predicated)
        return;
    tok = t->T[(*At)++];
    if (TYPE(tok) != R_PRED || INDEX(tok) != 0 || t->Pred == NOWHERE || ((tok >> 24 & 15) != 0 && (tok >> 24 & 15) != 13)) {
        Fail(t, SH_BAD);
        return;
    }
    for (k = 0; k < 4; k++) {
        const U32 r = Some(t, 1);
        const SRC p = Reg(t->Pred + (tok >> (16 + 2 * k) & 3)), yes = t->Deep ? Reg(t->Act) : Num(t, 1.0f), no = Num(t, 0.0f);

        if ((tok >> 24 & 15) == 13)
            Sel(t, r, p, no, yes);
        else
            Sel(t, r, p, yes, no);
        t->When[k] = Reg(r);
    }
    t->Cond = 1;
}

static DEST Dest(TR *t, U32 *At, U32 End, U32 Predicated)
{
    const U32 tok = t->T[(*At)++], type = TYPE(tok), rel = tok >> 13 & 1;
    DEST d;
    U32 k, n = INDEX(tok);

    Zero(&d, sizeof(d));
    if (rel) {                          /* o[aL + n] */
        for (k = t->Deep; k > 0 && t->L[k - 1].Loop != 2; k--) {
        }
        if (!t->New || t->Pixel || type != R_TEXOUT || k == 0 || TYPE(t->T[*At]) != R_LOOP) {
            Fail(t, SH_LATER);
            return d;
        }
        (*At)++;
        n += (U32)t->L[k - 1].Index;
    }
    d.Mask = tok >> 16 & 15;
    d.Sat = tok >> 20 & 1;
    if (!(tok & 0x80000000u) || (tok >> 24 & 15) != 0 || d.Mask == 0) {
        Fail(t, SH_BAD);
        return d;
    }
    if (type == R_TEMP && n < 32) {
        d.Base = Group(t, &t->Temp[n]);
    } else if (t->New && !t->Pixel && type == R_TEXOUT && n < 12) {
        d.Base = Group(t, &t->Out[n]);
    } else if (!t->New && !t->Pixel && type == R_RAST && n < 3) {
        d.Base = Group(t, &t->Out[n]);              /* position, fog, point size */
    } else if (!t->New && !t->Pixel && type == R_ATTR && n < 2) {
        d.Base = Group(t, &t->Out[4 + n]);
    } else if (!t->New && !t->Pixel && type == R_TEXOUT && n < 8) {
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
    Condition(t, At, Predicated);
    d.Move = d.Sat || t->Cond || (type == R_TEMP && Reads(t, *At, End, tok));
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

    for (k = 0; k < 4; k++) {
        if (d->Mask >> k & 1)           /* with a condition the old number may stay */
            t->Raw[d->Base + k] = t->Raw[d->Base + k] && t->Cond ? 2 : 0;
    }
    if (!d->Move)
        return;
    for (k = 0; k < 4; k++) {
        if (!(d->Mask >> k & 1))
            continue;
        if (t->Cond) {
            U32 v = d->T[k];

            if (d->Sat) {
                v = Some(t, 1);
                Two(t, I_MAX, v, Reg(d->T[k]), Reg(d->T[k]))->Sat = 1;
            }
            Sel(t, d->Base + k, t->When[k], Reg(v), Reg(d->Base + k));
        } else if (d->Sat) {
            Two(t, I_MAX, d->Base + k, Reg(d->T[k]), Reg(d->T[k]))->Sat = 1;
        } else {
            One(t, I_MOV, d->Base + k, Reg(d->T[k]));
        }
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

/* a to the power of b, a >= 0; 0 to the power of 0 is 1. Tame: nothing can become infinite: a is not 0, or b is above 0 */
static SRC Power(TR *t, SRC a, SRC b, int Tame)
{
    SRC l = Tmp1(t, I_LOG2, a);

    if (!Tame)
        l = Tmp2(t, I_MAX, l, Num(t, -HUGE_NUM));
    l = Tmp1(t, I_EXP2, Tmp2(t, I_MUL, l, b));
    return Tame ? l : Finite(t, l);
}

/* is the first number of this source a fixed one above 0? */
static int Above0(const TR *t, U32 Tok)
{
    union { U32 U; float F; } v;
    const U32 n = INDEX(Tok), mod = Tok >> 24 & 15;

    if (TYPE(Tok) != R_CONST || (Tok >> 13 & 1) || n >= 256 || !t->Defd[n] || mod > 1)
        return 0;
    v.U = t->DefVal[n][Tok >> 16 & 3];
    return mod == 1 ? v.F < 0.0f : v.F > 0.0f;
}

/* ---- declarations: a first look through the whole program ---- */

static U32 LengthOf(const U32 *T, U32 At)   /* words after the one that names the instruction */
{
    const U32 tok = T[At];

    return (tok & 0xFFFF) == 0xFFFE ? tok >> 16 & 0x7FFF : tok >> 24 & 15;
}

static U32 Length(const TR *t, U32 At)
{
    return LengthOf(t->T, At);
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
        } else if (op == 48) {          /* defi i#, 4 whole numbers */
            const U32 n = INDEX(t->T[at + 1]);

            if (len != 5 || TYPE(t->T[at + 1]) != R_INTC || n >= 16) {
                Fail(t, SH_BAD);
                return;
            }
            t->DefdI[n] = 1;
            for (k = 0; k < 4; k++)
                t->DefI[n][k] = (int)t->T[at + 2 + k];
        } else if (op == 47) {          /* defb b#, 0 or not */
            const U32 n = INDEX(t->T[at + 1]);

            if (len != 2 || TYPE(t->T[at + 1]) != R_BOOLC || n >= 16) {
                Fail(t, SH_BAD);
                return;
            }
            t->DefdB[n] = 1;
            t->DefB[n] = t->T[at + 2] != 0;
        } else if (op == 31) {          /* dcl */
            const U32 what = t->T[at + 1], reg = t->T[at + 2], n = INDEX(reg);

            if (len != 2) {
                Fail(t, SH_BAD);
                return;
            }
            if (TYPE(reg) == R_SAMPLER && t->Pixel && n < 16) {
                p->SamplerKind[n] = (unsigned char)(what >> 27 & 15);
            } else if (t->New && TYPE(reg) == (t->Pixel ? R_MISC : R_SAMPLER)) {
                continue;               /* vPos, vFace; textures for corners */
            } else if (t->New && !t->Pixel && TYPE(reg) == R_TEXOUT && n < 12) {
                const U32 key = SH_KEY(what & 15, what >> 16 & 15);

                if (t->OutKey[n] != NOWHERE && t->OutKey[n] != key) {   /* two values packed into one register */
                    Fail(t, SH_LATER);
                    return;
                }
                t->OutKey[n] = (unsigned short)key;
            } else if (TYPE(reg) == R_INPUT && n < 16 && t->In[n] != NOWHERE && (usage[n] ^ what) & 0xF001F) {
                Fail(t, SH_LATER);
                return;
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
                if (TYPE(s) == R_CONST && (s >> 13 & 1) && k < at + len && TYPE(t->T[k + 1]) != R_LOOP)
                    t->Relative = 1;    /* c[a0 + n]; with aL the place is known */
                if (TYPE(s) == R_INPUT && (s >> 13 & 1))
                    t->AnyIn = 1;
                if (k == at + 1 && op != 65 && op != 41 && op != 45)        /* the target; only texkill, if_lt and break_lt read there */
                    continue;
                {
                    U32 c, m = 0;

                    if (op == 65) {
                        m = 7;
                    } else if (op == 66 || op == 93 || op == 95) {      /* texld, texldd, texldl: two or three coordinates, and w if it is used */
                        U32 q, want;

                        for (q = at + 2; q < at + len && TYPE(t->T[q]) != R_SAMPLER; q++) {
                        }
                        q = INDEX(t->T[q]);
                        want = (q < 16 && p->SamplerKind[q] == 2 ? 3 : 7) | ((t->T[at] >> 16 & 0xFF) != 0 || op == 95 ? 8 : 0);

                        for (c = 0; c < 4; c++) {
                            if (want >> c & 1)
                                m |= 1u << (s >> (16 + 2 * c) & 3);
                        }
                    } else {
                        for (c = 0; c < 4; c++)
                            m |= 1u << (s >> (16 + 2 * c) & 3);
                    }
                    if (TYPE(s) == R_INPUT && INDEX(s) < 16)
                        t->Read[INDEX(s)] |= (unsigned char)m;
                    if (TYPE(s) == R_MISC && INDEX(s) == 0)
                        t->ReadSpot |= (unsigned char)m;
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
            if (t->In[k] == NOWHERE)
                continue;
            t->In[k] = NOWHERE;
            p->Input[p->Inputs].Usage = (unsigned char)(usage[k] & 31);
            p->Input[p->Inputs].Index = (unsigned char)(usage[k] >> 16 & 15);
            p->Input[p->Inputs].Number = (unsigned char)k;
            p->Input[p->Inputs].Reg = (unsigned char)Group(t, &t->In[k]);
            p->Inputs++;
        }
        return;
    }
    /* pixel program: r0.xy holds the place inside the triangle; everything that is read is worked out at the start */
    t->Next = 4;
    for (k = 0; k < 10; k++) {
        const int tex = k < 8 && !t->New;
        const U32 n = tex || t->New ? k : k - 8, link = t->New ? n : tex ? SH_LINK_TEX(n) : SH_LINK_COL(n);
        const U32 m = !((tex ? ps_t : ps_v) >> n & 1) ? 0 : tex ? t->ReadT[n] : t->AnyIn ? 15 : t->Read[n];
        unsigned short *slot = tex ? &t->Tex[n] : &t->In[n];
        U32 c, r;

        if (*slot != NOWHERE)
            *slot = NOWHERE;
        else
            continue;
        r = Group(t, slot);
        if (m == 0)
            continue;
        p->Link[link] = (unsigned char)p->LinkSize;
        p->LinkMask[link] = (unsigned char)m;
        if (t->New)
            p->Key[link] = (unsigned char)SH_KEY(usage[n] & 15, usage[n] >> 16 & 15);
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
    if (t->Fog || t->ReadSpot) {        /* fog: its strength, or depth and distance; place on the screen: x, y and what they are divided by */
        const U32 link = t->Fog == SH_FOG_CORNER ? SH_LINK_FOG : SH_LINK_PLACE, r = Group(t, &t->FogIn);
        const U32 m = t->ReadSpot ? 11 : link == SH_LINK_FOG ? 1 : t->Fog & SH_FOG_W ? 8 : 12;

        p->Link[link] = (unsigned char)p->LinkSize;
        p->LinkMask[link] = (unsigned char)m;
        for (k = 0; k < 4; k++) {
            INS *i;

            if (!(m >> k & 1))
                continue;
            i = Put(t, I_BARY, r + k);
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
    [34] = 2, [35] = 2, [36] = 2, [37] = 2, [46] = 2, [78] = 2, [79] = 2, [88] = 4, [90] = 4, [91] = 2, [92] = 2, [94] = 3,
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

/* number Act = all levels together */
static void Together(TR *t)
{
    U32 k;

    for (k = 0; k < t->Deep; k++) {
        if (k == 0)
            One(t, I_MOV, t->Act, Reg(t->Level[0]));
        else
            Sel(t, t->Act, Reg(t->Level[k]), Reg(t->Act), Num(t, 0.0f));
    }
}

static const unsigned char g_Compare[8] = {255, C_GT, C_EQ, C_GE, C_LT, C_NE, C_LE, 255};      /* D3DSPC_*, bits 16-18 of the instruction */

/* the condition of if, if_lt, break_lt...: a number that is not 0 if it holds; at = its first word */
static SRC Asked(TR *t, U32 Op, U32 How, U32 *At, U32 End)
{
    SRC v = Reg(0);

    if (Op == 41 || Op == 45) {         /* two numbers are compared */
        ARG a, b;

        a = Source(t, At, 1);
        b = Source(t, At, 1);
        if (g_Compare[How & 7] == 255)
            Fail(t, SH_BAD);
        else if (!t->Err)
            v = Cmp(t, g_Compare[How & 7], a.S[0], b.S[0]);
    } else {
        const U32 tok = *At < End ? t->T[(*At)++] : 0, n = INDEX(tok), no = (tok >> 24 & 15) == 13;

        if ((tok >> 24 & 15) != 0 && !no) {
            Fail(t, SH_BAD);
        } else if (TYPE(tok) == R_BOOLC && n < 16) {
            v = Num(t, 0.0f);
            if (t->DefdB[n])
                v = Num(t, t->DefB[n] ? 1.0f : 0.0f);
            else
                v.Num = (unsigned short)(4 * BoolPlace(t, n));
        } else if (TYPE(tok) == R_PRED && n == 0 && t->Pred != NOWHERE) {
            v = Reg(t->Pred + (tok >> 16 & 3));
        } else {
            Fail(t, SH_BAD);
        }
        v = v.File == F_CONST ? InReg(t, v) : v;
        if (no && !t->Err) {
            const U32 r = Some(t, 1);

            Sel(t, r, v, Num(t, 0.0f), Num(t, 1.0f));
            v = Reg(r);
        }
    }
    if (*At != End)
        Fail(t, SH_BAD);
    return v;
}

/* if, else, endif, rep, loop and their ends. Returns the word to go on with, 0 = it is another instruction */
static U32 Flow(TR *t, U32 At)
{
    const U32 op = t->T[At] & 0xFFFF, len = Length(t, At), end = At + 1 + len;
    U32 at = At + 1, k;

    switch (op) {
    case 40: case 41: {                 /* if, if_lt and the like */
        SRC v;

        t->Scratch = 0;
        if (t->Deep >= LEVELS) {
            Fail(t, SH_BIG);
            return end;
        }
        v = Asked(t, op, t->T[At] >> 16, &at, end);
        if (t->Err)
            return end;
        One(t, I_MOV, t->Level[t->Deep], v);
        t->L[t->Deep].Loop = 0;
        t->Deep++;
        Together(t);
        return end;
    }
    case 42:                            /* else */
    case 43:                            /* endif */
        t->Scratch = 0;
        if (t->Deep == 0 || t->L[t->Deep - 1].Loop != 0 || len != 0) {
            Fail(t, SH_BAD);
            return end;
        }
        if (op == 42) {
            const U32 c = t->Level[t->Deep - 1];

            Sel(t, c, Reg(c), Num(t, 0.0f), Num(t, 1.0f));
        } else {
            t->Deep--;
        }
        Together(t);
        return end;
    case 27: case 38: {                 /* loop aL, i#; rep i# */
        const U32 tok = len == (op == 27 ? 2u : 1u) ? t->T[end - 1] : 0, n = INDEX(tok);

        t->Scratch = 0;
        if (TYPE(tok) != R_INTC || n >= 16) {
            Fail(t, SH_BAD);
            return end;
        }
        if (!t->DefdI[n]) {             /* the number of rounds comes with the drawing: one program for each */
            for (k = 0; k < 4; k++)
                t->DefI[n][k] = t->State ? t->State->Int[n][k] : 0;
        }
        if (t->Deep >= LEVELS || t->DefI[n][0] > 255) {
            Fail(t, SH_BIG);
            return end;
        }
        if (t->DefI[n][0] <= 0) {       /* no round at all: on behind its end */
            U32 inside = 1, to = end;

            while (t->T[to] != 0xFFFF) {
                const U32 e = t->T[to] & 0xFFFF;

                to += 1 + Length(t, to);
                if (e == 27 || e == 38)
                    inside++;
                if ((e == 29 || e == 39) && --inside == 0)
                    return to;
            }
            Fail(t, SH_BAD);
            return end;
        }
        One(t, I_MOV, t->Level[t->Deep], Num(t, 1.0f));
        t->L[t->Deep].Loop = op == 27 ? 2 : 1;
        t->L[t->Deep].Start = end;
        t->L[t->Deep].Rounds = (U32)t->DefI[n][0];
        t->L[t->Deep].Index = t->DefI[n][1];
        t->L[t->Deep].Step = t->DefI[n][2];
        t->Deep++;
        Together(t);
        return end;
    }
    case 29: case 39:                   /* endloop, endrep: the next round, or on */
        t->Scratch = 0;
        if (t->Deep == 0 || t->L[t->Deep - 1].Loop != (op == 29 ? 2u : 1u)) {
            Fail(t, SH_BAD);
            return end;
        }
        k = t->Deep - 1;
        if (--t->L[k].Rounds != 0) {
            t->L[k].Index += t->L[k].Step;
            return t->L[k].Start;
        }
        t->Deep--;
        Together(t);
        return end;
    case 44: case 45: case 96: {        /* break, break_lt and the like, breakp */
        SRC v;

        t->Scratch = 0;
        for (k = t->Deep; k > 0 && t->L[k - 1].Loop == 0; k--) {
        }
        if (k == 0) {
            Fail(t, SH_BAD);
            return end;
        }
        v = op == 44 ? Reg(t->Act) : Asked(t, op, t->T[At] >> 16, &at, end);
        if (t->Err)
            return end;
        if (op != 44) {                 /* only if this place is reached at all */
            const U32 r = Some(t, 1);

            Sel(t, r, v, Reg(t->Act), Num(t, 0.0f));
            v = Reg(r);
        }
        Sel(t, t->Level[k - 1], v, Num(t, 0.0f), Reg(t->Level[k - 1]));
        Together(t);
        return end;
    }
    default:
        return 0;
    }
}

/* a constant that the driver itself fills in */
static SRC Own(TR *t, U32 N, U32 C)
{
    SRC s = {0, F_CONST, 0, 0};

    s.Num = (unsigned short)(4 * ConstOf(t, N) + C);
    return s;
}

/* half the binary logarithm of the larger one of two squared lengths */
static SRC HalfLog(TR *t, SRC a, SRC b)
{
    return Tmp2(t, I_MUL, Tmp1(t, I_LOG2, Tmp2(t, I_MAX, a, b)), Num(t, 0.5f));
}

/* which level of texture N fits, if the coordinates change by X and Y to the neighbouring pixels? */
static SRC Level(TR *t, const ARG *P, const ARG *X, const ARG *Y, U32 N, U32 Coords)
{
    SRC l[2], m;
    U32 k, c;

    for (k = 0; k < 2; k++) {
        const ARG *g = k ? Y : X;

        l[k] = Num(t, 0.0f);
        for (c = 0; c < Coords; c++) {
            SRC v = Coords == 2 ? Tmp2(t, I_MUL, g->S[c], Own(t, SH_TEX_SIZE + N, c)) : InReg(t, g->S[c]);

            l[k] = c == 0 ? Tmp2(t, I_MUL, v, v) : TmpMad(t, v, v, l[k]);
        }
    }
    m = HalfLog(t, l[0], l[1]);
    if (Coords == 2)
        return m;
    /* a side of a cube is twice as wide as the longest coordinate */
    l[0] = Tmp2(t, I_MAX, Tmp2(t, I_MAX, Abs(P->S[0]), Abs(P->S[1])), Abs(P->S[2]));
    l[0] = Tmp2(t, I_MUL, Tmp1(t, I_RCP, l[0]), Num(t, 0.5f));
    return Tmp2(t, I_ADD, m, Tmp1(t, I_LOG2, Tmp2(t, I_MUL, l[0], Own(t, SH_TEX_SIZE + N, 0))));
}

/* the place on the screen as whole numbers, from the position: the chip would have it, too, but only in a form of its own */
static void Find(TR *t)
{
    U32 k;

    t->Scratch = 0;
    {
        const SRC w = Tmp1(t, I_RCP, Reg(t->FogIn + 3));

        for (k = 0; k < 2; k++)
            One(t, I_RNDNE, t->Spot + k, TmpMad(t, Tmp2(t, I_MUL, Reg(t->FogIn + k), w), Own(t, SH_VIEW, 2 * k), Own(t, SH_VIEW, 2 * k + 1)));
        One(t, I_MOV, t->Spot + 2, Num(t, 0.0f));
        One(t, I_MOV, t->Spot + 3, Num(t, 0.0f));
    }
}

static void Translate(TR *t, U32 At)
{
    const U32 op = t->T[At] & 0xFFFF, len = Length(t, At), end = At + 1 + len, pred = t->T[At] >> 28 & 1;
    U32 at = At + 1, k, need, raw = 0;
    ARG a, b, c;
    DEST d;
    SRC v;

    t->Scratch = 0;
    if (op == 0 || op == 31 || op == 81 || op == 47 || op == 48 || op == 0xFFFE)
        return;
    if (op == 65) {                     /* texkill: no pixel if x, y or z is below 0 */
        const U32 tok = t->T[at], n = INDEX(tok), mask = tok >> 16 & 7;
        U32 base;

        if (!t->Pixel || len != 1 || !((TYPE(tok) == R_TEMP && n < 32) || (TYPE(tok) == R_ADDR && n < 8 && t->Tex[n] != NOWHERE)) || pred) {
            Fail(t, SH_BAD);
            return;
        }
        base = TYPE(tok) == R_TEMP ? Group(t, &t->Temp[n]) : t->Tex[n];
        for (k = 0; k < 3; k++) {
            SRC x = Reg(base + k);

            if (!(mask >> k & 1))
                continue;
            if (t->Deep) {              /* on the other branch it does not count */
                x = Reg(Some(t, 1));
                Sel(t, x.Num, Reg(t->Act), Reg(base + k), Num(t, 0.0f));
            }
            Two(t, I_CMPS, P0, x, Zero0())->Cond = C_LT;
            Put(t, I_KILL, SH_NONE)->N = 0;
        }
        t->P->Kills = 1;
        return;
    }
    if (op == 66 || op == 93 || op == 95) {     /* texld dst, coordinates, sampler; texldl: w names the level; texldd: two gradients follow */
        U32 how = t->T[At] >> 16 & 0xFF, s = 0, n, kind, coords, r;
        INS *i;

        if (!t->Pixel) {                /* textures for corners */
            Fail(t, SH_LATER);
            return;
        }
        for (k = At + 2; k < end && TYPE(s) != R_SAMPLER; k++)
            s = t->T[k];
        n = INDEX(s);
        kind = n < 16 ? t->P->SamplerKind[n] : 0;
        coords = kind == 2 ? 2 : 3;
        if (TYPE(s) != R_SAMPLER || kind < 2 || kind > 4 || how > 2 || (op != 66 && how != 0)) {
            Fail(t, SH_BAD);
            return;
        }
        if (op == 95)
            how = 3;
        if ((s >> 16 & 0xFF) != 0xE4) {
            Fail(t, SH_LATER);
            return;
        }
        d = Dest(t, &at, op == 93 ? end : at + 1, pred);        /* the chip reads everything before it writes */
        if (d.Mask != 15 && !t->Err) {  /* it always writes four */
            const U32 four = Some(t, 4);

            d.Move = 1;
            for (k = 0; k < 4; k++)
                d.T[k] = four + k;
        }
        a = Source(t, &at, how ? 15 : coords == 3 ? 7 : 3);
        at++;                           /* the sampler */
        if (op == 93) {                 /* the level that the gradients ask for */
            const U32 need3 = coords == 3 ? 7 : 3;

            b = Source(t, &at, need3);
            c = Source(t, &at, need3);
            if (!t->Err)
                a.S[3] = Level(t, &a, &b, &c, n, coords);
            how = 3;
        }
        if (at != end) {
            Fail(t, SH_BAD);
            return;
        }
        if (t->Err)
            return;
        if (how == 1) {                 /* divided by w */
            v = Tmp1(t, I_RCP, Tmp2(t, I_ADD, a.S[3], Num(t, TINY_NUM)));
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
        if (how >= 2)
            v = InReg(t, a.S[3]);
        i = Put(t, how == 2 ? I_SAMB : how == 3 ? I_SAML : I_SAM, d.T[0]);
        i->Mask = 15;
        i->N = (unsigned char)(how >= 2 ? 2 : 1);
        i->S[0] = Reg(r);
        if (how >= 2)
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
    if (op == 94) {                     /* setp_lt p0, a, b */
        const U32 tok = t->T[at++], how = g_Compare[t->T[At] >> 16 & 7];

        if (TYPE(tok) != R_PRED || INDEX(tok) != 0 || how == 255 || pred) {
            Fail(t, SH_BAD);
            return;
        }
        a = Source(t, &at, tok >> 16 & 15);
        b = Source(t, &at, tok >> 16 & 15);
        if (at != end)
            Fail(t, SH_BAD);
        for (k = 0; k < 4 && !t->Err; k++) {
            if (!(tok >> (16 + k) & 1))
                continue;
            v = Cmp(t, how, a.S[k], b.S[k]);
            if (t->Deep)
                Sel(t, t->Pred + k, Reg(t->Act), v, Reg(t->Pred + k));
            else
                One(t, I_MOV, t->Pred + k, v);
        }
        return;
    }
    d = Dest(t, &at, end, pred);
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
    t->KeepRaw = op == 6;
    if (g_Sources[op] > 1)
        a = Source(t, &at, need);
    t->KeepRaw = 0;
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
        v = a.S[0];
        if (v.File != F_REG || t->Raw[v.Num] != 1)
            v = Tmp2(t, I_ADD, v, Num(t, TINY_NUM));
        Spread(t, &d, Tmp1(t, I_RCP, v));
        break;
    case 7:                             /* rsq, of the absolute value */
        v = Tmp1(t, I_RSQ, Abs(a.S[0]));
        raw = d.Sat || TYPE(t->T[At + 1]) != R_TEMP ? 0 : t->Cond ? 2 : 1;
        Spread(t, &d, raw || d.Sat ? v : Finite(t, v));
        break;
    case 14: case 78:                   /* exp */
        v = Tmp1(t, I_EXP2, a.S[0]);
        Spread(t, &d, d.Sat ? v : Finite(t, v));
        break;
    case 15: case 79:                   /* log, of the absolute value */
        v = Tmp1(t, I_LOG2, Abs(a.S[0]));
        Spread(t, &d, d.Sat ? v : Tmp2(t, I_MAX, v, Num(t, -HUGE_NUM)));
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
        Spread(t, &d, Power(t, Abs(a.S[0]), b.S[0], Above0(t, t->T[end - 1])));
        break;
    case 36:                            /* nrm */
        v = Finite(t, Tmp1(t, I_RSQ, Dot(t, &a, &a, 3)));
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
            e = Finite(t, Power(t, y, e, 1));   /* only taken for y above 0 */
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
            case 91: case 92:           /* dsx, dsy: how much it changes to the next pixel */
                One(t, op == 91 ? I_DSX : I_DSY, to, InReg(t, x));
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
    for (k = 0; k < 4 && raw; k++) {
        if (d.Mask >> k & 1)
            t->Raw[d.Base + k] = (unsigned char)raw;
    }
}

/* ---- making it shorter: straight on, without jumps, so every number has one last writer at every place ---- */

/* what does it read and write? The numbers of S[0..N-1] come first and in their order, constants left out */
static void Uses(const INS *i, USE *u)
{
    const U32 kind = KIND(i->Op);
    U32 k;

    u->Srcs = u->Dsts = 0;
    for (k = 0; k < i->N; k++) {
        if (i->S[k].File == F_REG)
            u->Src[u->Srcs++] = i->S[k].Num;
    }
    if (i->Op == I_BARY)
        u->Src[u->Srcs++] = 1;          /* r0.xy */
    if (kind == 5 && !ALONE(i->Op)) {
        u->Src[u->Srcs++] = (unsigned short)(i->S[0].Num + 1u);
        if (i->Three)
            u->Src[u->Srcs++] = (unsigned short)(i->S[0].Num + 2u);
    }
    if (i->Op == I_ADDR)
        u->Src[u->Srcs++] = HALF0;
    if (i->Op == I_MOVREL)
        u->Src[u->Srcs++] = A0;
    if (i->Op == I_KILL)
        u->Src[u->Srcs++] = P0;
    if (i->Op == I_F2S) {
        u->Dst[u->Dsts++] = HALF0;
    } else if (kind == 5 && !ALONE(i->Op)) {
        for (k = 0; k < 4; k++)
            u->Dst[u->Dsts++] = (unsigned short)(i->Dst + k);
    } else if (kind != 0) {
        u->Dst[u->Dsts++] = i->Dst;
    }
}

static const USE *UseOf(TR *t, U32 N)
{
    if (!t->Known[N]) {
        Uses(&t->I[N], &t->Use[N]);
        t->Known[N] = 1;
    }
    return &t->Use[N];
}

static int Has(const unsigned short *List, U32 N, U32 Num)
{
    while (N--) {
        if (List[N] == Num)
            return 1;
    }
    return 0;
}

/* is number Num of the results of the whole program? */
static int IsResult(const TR *t, U32 Num)
{
    U32 k;

    for (k = 0; k < 16; k++) {
        if (t->Out[k] != NOWHERE && Num >= t->Out[k] && Num < t->Out[k] + 4u)
            return 1;
    }
    return 0;
}

/* is the value that Num has after instruction At still needed? */
static int Needed(TR *t, U32 At, U32 Num)
{
    U32 n;

    for (n = At + 1; n < t->N; n++) {
        const USE *u = UseOf(t, n);

        if (Has(u->Src, u->Srcs, Num))
            return 1;
        if (Has(u->Dst, u->Dsts, Num))
            return 0;
    }
    return IsResult(t, Num);
}

/* a source that names copy C of number: what stands there after the copy is left out */
static SRC Through(SRC Outer, SRC C)
{
    if (Outer.Abs) {
        C.Abs = 1;
        C.Neg = Outer.Neg;
    } else {
        C.Neg ^= Outer.Neg;
    }
    return C;
}

/* may instruction i have source s at place k? */
static int Fits(const INS *i, U32 k, SRC s)
{
    const U32 kind = KIND(i->Op);

    switch (kind) {
    case 1:
        return i->Op == I_MOV ? s.File != F_INT && !s.Neg && !s.Abs : s.File == F_REG && !s.Neg && !s.Abs;
    case 2:
        if (i->Op == I_BARY)
            return 0;
        return s.File != F_CONST || i->N < 2 || i->S[k ^ 1].File != F_CONST;
    case 3:
        if (s.Abs || (s.Neg && i->Op != I_MAD) || s.File == F_INT)
            return 0;
        if (k == 1)
            return s.File == F_REG;
        return s.File != F_CONST || i->S[2 - k].File != F_CONST;
    case 4:
        return s.File == F_REG;
    default:
        return s.File == F_REG && !s.Neg && !s.Abs;
    }
}

/* sources that name a copy name the original instead */
static void Forward(TR *t)
{
    static SRC copy[REGS];              /* callers take turns */
    static unsigned short list[REGS];   /* the numbers that are copies now */
    unsigned char is[REGS];
    U32 n, k, r, many_ = 0;
    USE u;

    Zero(is, sizeof(is));
    for (n = 0; n < t->N; n++) {
        INS *i = &t->I[n];

        if (KIND(i->Op) == 5 && !ALONE(i->Op)) {        /* the coordinates have to be neighbours */
            const U32 many = i->Three ? 3 : 2, from = i->S[0].Num;
            int ok = is[from] != 0;

            for (k = 0; k < many && ok; k++)
                ok = is[from + k] && copy[from + k].File == F_REG && !copy[from + k].Neg && !copy[from + k].Abs && copy[from + k].Num == copy[from].Num + k;
            if (ok && (copy[from].Num & 3) + many <= 4)
                i->S[0] = copy[from];
            if (i->N > 1 && is[i->S[1].Num] && Fits(i, 1, copy[i->S[1].Num]))
                i->S[1] = copy[i->S[1].Num];
        } else if (i->Op != I_BARY) {
            for (k = 0; k < i->N; k++) {
                if (i->S[k].File == F_REG && i->S[k].Num < REGS && is[i->S[k].Num]) {
                    const SRC s = Through(i->S[k], copy[i->S[k].Num]);

                    if (Fits(i, k, s)) {
                        i->S[k] = s;
                    } else if (i->Op == I_MOV && s.File != F_INT) {
                        i->Op = I_ABSNEG;       /* a plain copy of a changed one */
                        i->S[k] = s;
                    } else if (i->Op == I_MAD && k < 2 && !s.Abs && i->S[k ^ 1].File == F_REG && !i->S[k ^ 1].Abs) {
                        const SRC other = i->S[k ^ 1];  /* the factors change places */

                        if (Fits(i, 0, s) && k == 1) {
                            i->S[0] = s;
                            i->S[1] = other;
                        }
                    }
                }
            }
        }
        t->Known[n] = 0;
        Uses(i, &u);
        for (k = 0; k < u.Dsts; k++) {
            if (u.Dst[k] >= REGS)
                continue;
            for (r = 0; r < many_;) {
                const U32 c = list[r];

                if (c == u.Dst[k] || (copy[c].File == F_REG && copy[c].Num == u.Dst[k])) {
                    is[c] = 0;
                    list[r] = list[--many_];
                } else {
                    r++;
                }
            }
        }
        if ((i->Op == I_MOV || i->Op == I_ABSNEG) && !i->Sat && i->Dst < REGS && !(i->S[0].File == F_REG && (i->S[0].Num == i->Dst || i->S[0].Num >= REGS))) {
            copy[i->Dst] = i->S[0];
            is[i->Dst] = 1;
            list[many_++] = i->Dst;
        }
    }
}

/* leaves out what nobody reads, from the end to the start */
static int Sweep(TR *t)
{
    unsigned char live[NUMS];
    U32 n, k, to = t->N;
    int less = 0;
    USE u;

    for (k = 0; k < NUMS; k++)
        live[k] = (unsigned char)IsResult(t, k);
    for (n = t->N; n-- > 0;) {
        INS *i = &t->I[n];
        int need = KIND(i->Op) == 0;

        Uses(i, &u);
        for (k = 0; k < u.Dsts; k++)
            need |= live[u.Dst[k]];
        if (i->Op == I_MOV && i->S[0].File == F_REG && i->S[0].Num == i->Dst)
            need = 0;                   /* onto itself */
        if (!need) {
            less = 1;
            continue;
        }
        for (k = 0; k < u.Dsts; k++)
            live[u.Dst[k]] = 0;
        for (k = 0; k < u.Srcs; k++)
            live[u.Src[k]] = 1;
        t->I[--to] = *i;
    }
    for (k = 0; to + k < t->N; k++)
        t->I[k] = t->I[to + k];
    t->N = k;
    Zero(t->Known, sizeof(t->Known));
    return less;
}

/* is number Num read or written between two instructions, both left out? */
static int Touched(TR *t, U32 From, U32 To, U32 Num)
{
    U32 n;

    for (n = From + 1; n < To; n++) {
        const USE *u = UseOf(t, n);

        if (Has(u->Src, u->Srcs, Num) || Has(u->Dst, u->Dsts, Num))
            return 1;
    }
    return 0;
}

/* can everything that reads Num between two instructions read another number instead? Not coordinates: they are neighbours */
static int CanRename(TR *t, U32 From, U32 To, U32 Num)
{
    U32 n;

    for (n = From + 1; n < To; n++) {
        if (KIND(t->I[n].Op) == 5 && !ALONE(t->I[n].Op) && Has(UseOf(t, n)->Src, UseOf(t, n)->Srcs, Num))
            return 0;
    }
    return 1;
}

static void Rename(TR *t, U32 From, U32 To, U32 Num, U32 New)
{
    U32 n, k;

    for (n = From + 1; n < To; n++) {
        for (k = 0; k < t->I[n].N; k++) {
            if (t->I[n].S[k].File == F_REG && t->I[n].S[k].Num == Num) {
                t->I[n].S[k].Num = (unsigned short)New;
                t->Known[n] = 0;
            }
        }
    }
}

static void Drop(TR *t, U32 At)
{
    t->I[At].Op = I_MOV;                /* onto itself: Sweep takes it out */
    t->I[At].N = 1;
    t->I[At].Sat = 0;
    t->I[At].Dst = 0;
    t->I[At].S[0] = Reg(0);
    t->Known[At] = 0;
}

/* the last instruction before At that writes Num, or N */
static U32 Writer(TR *t, U32 At, U32 Num)
{
    while (At-- > 0) {
        if (Has(UseOf(t, At)->Dst, UseOf(t, At)->Dsts, Num))
            return At;
    }
    return t->N;
}

/* a result that is only copied goes to the copy's place at once */
static int Direct(TR *t)
{
    U32 n, k, j;
    int less = 0;

    for (n = 0; n < t->N; n++) {
        INS *m = &t->I[n];
        const U32 to = m->Dst, from = m->S[0].Num;
        const int clamp = m->Op == I_MAX && m->Sat && m->S[1].File == F_REG && m->S[1].Num == from && !m->S[0].Neg && !m->S[0].Abs && !m->S[1].Neg && !m->S[1].Abs;

        if (!(m->Op == I_MOV || clamp) || m->S[0].File != F_REG || to >= REGS || from >= REGS)
            continue;
        if (to == from && !clamp)
            continue;
        j = Writer(t, n, from);
        if (j >= t->N)
            continue;
        if (KIND(t->I[j].Op) != 5 || ALONE(t->I[j].Op)) {
            const U32 kind = KIND(t->I[j].Op);

            if (t->I[j].Op == I_BARY && clamp)
                continue;
            if (clamp && ((kind != 2 && kind != 3) || t->I[j].Op == I_CMPS || t->I[j].Op == I_SEL || Touched(t, j, n, from)))
                continue;               /* only arithmetic can clamp its result, and nobody else may want it as it was */
            if ((to != from && (Needed(t, n, from) || Touched(t, j, n, to))) || !CanRename(t, j, n, from))
                continue;
            t->I[j].Dst = (unsigned short)to;
            t->I[j].Sat |= (unsigned char)clamp;
            t->Known[j] = 0;
            Rename(t, j, n, from, to);
            Drop(t, n);
            less = 1;
        } else if (!clamp) {            /* four results of a texture together */
            const U32 base = t->I[j].Dst, part = from - base;
            U32 at[4], ok = to >= part && ((to - part) & 3) == 0, goal = to - part;

            if (!ok || goal == base)
                continue;
            for (k = 0; k < 4 && ok; k++) {
                U32 q;

                at[k] = t->N;
                for (q = j + 1; q < t->N; q++) {
                    const INS *i = &t->I[q];

                    if (i->Op == I_MOV && i->S[0].File == F_REG && i->S[0].Num == base + k && i->Dst == goal + k) {
                        at[k] = q;
                        break;
                    }
                    if (Has(UseOf(t, q)->Dst, UseOf(t, q)->Dsts, base + k))
                        break;
                }
                if (at[k] < t->N)
                    ok = !Needed(t, at[k], base + k) && !Touched(t, j, at[k], goal + k) && CanRename(t, j, at[k], base + k);
                else
                    ok = !Needed(t, j, base + k) && !Needed(t, j, goal + k);
            }
            if (!ok)
                continue;
            for (k = 0; k < 4; k++) {
                if (at[k] < t->N) {
                    Rename(t, j, at[k], base + k, goal + k);
                    Drop(t, at[k]);
                }
            }
            t->I[j].Dst = (unsigned short)goal;
            t->Known[j] = 0;
            less = 1;
        }
    }
    return less;
}

/* cycles that have to lie between the instruction that writes Num and this reader (ir3_delay.c) */
static U32 Gap(const INS *i, U32 Num)
{
    const U32 kind = KIND(i->Op);

    if (Num == A0 || Num == P0 || kind == 0 || kind >= 4)
        return 6;
    if (kind == 3 && i->S[2].File == F_REG && Num == i->S[2].Num && !(i->S[0].File == F_REG && i->S[0].Num == Num) && i->S[1].Num != Num && i->Op == I_MAD)
        return 1;                       /* the number that is added is read two cycles later */
    return 3;
}

#define WINDOW 64                       /* how far an instruction may move up */
#define MAX_EDGES (16 * MAX_INS)

typedef struct _ORDER {                 /* callers take turns, as with the rest */
    INS            Out[MAX_INS];
    USE            Use[MAX_INS];
    U32            Way[MAX_INS], Start[MAX_INS];
    unsigned short Wait[MAX_INS];       /* how many instructions have to come before it that are not placed yet */
    unsigned char  Gone[MAX_INS];
    /* who has to come after whom: Head[n] = first entry for n, 0 = none; Num = the number that is handed over, or NUMS */
    unsigned short Head[MAX_INS], Next[MAX_EDGES], To[MAX_EDGES], Num[MAX_EDGES];
    U32            Edges;
    /* while the lists are made */
    unsigned short Writer[NUMS];        /* + 1 */
    unsigned short Reader[NUMS];        /* first entry of the readers since then, 0 = none */
    unsigned short RNext[8 * MAX_INS], RWho[8 * MAX_INS];
} ORDER;

static void After(TR *t, ORDER *o, U32 First, U32 Then, U32 Num)
{
    const U32 e = ++o->Edges;

    if (e >= MAX_EDGES) {
        Fail(t, SH_BIG);
        o->Edges = 0;
        return;
    }
    o->To[e] = (unsigned short)Then;
    o->Num[e] = (unsigned short)Num;
    o->Next[e] = o->Head[First];
    o->Head[First] = (unsigned short)e;
    o->Wait[Then]++;
}

/* cycles until instruction N can use number Num of instruction From: a guess for the slow ones */
static U32 Late(const TR *t, U32 From, U32 N, U32 Num)
{
    const U32 kind = KIND(t->I[From].Op);

    return kind == 5 ? 30 : kind == 4 ? 10 : Gap(&t->I[N], Num);
}

/* other instructions into the waiting times: always the one that can start first; of those the one with the longest way to the end */
static void Order(TR *t)
{
    static ORDER work;
    ORDER *o = &work;
    U32 n, k, e, now = 0, done, first = 0, reads = 0, kill = MAX_INS, bary[4 * SH_LINKS], barys = 0;

    Zero(o->Writer, sizeof(o->Writer));
    Zero(o->Reader, sizeof(o->Reader));
    o->Edges = 0;
    for (n = 0; n < t->N; n++) {
        const USE *u = &o->Use[n];

        Uses(&t->I[n], &o->Use[n]);
        o->Head[n] = 0;
        o->Wait[n] = 0;
        o->Gone[n] = 0;
        o->Start[n] = 0;
        for (k = 0; k < u->Srcs; k++) {         /* after the one that writes what it reads */
            const U32 r = u->Src[k];

            if (o->Writer[r])
                After(t, o, o->Writer[r] - 1u, n, r);
        }
        for (k = 0; k < u->Dsts; k++) {         /* after all that still read or have written what it writes */
            const U32 r = u->Dst[k];

            for (e = o->Reader[r]; e != 0; e = o->RNext[e]) {
                if (o->RWho[e] != n)
                    After(t, o, o->RWho[e], n, NUMS);
            }
            if (o->Writer[r])
                After(t, o, o->Writer[r] - 1u, n, NUMS);
        }
        if (t->I[n].Op == I_KILL) {             /* ir3_sched.c: no kill before the last value from the corners */
            if (kill != MAX_INS)
                After(t, o, kill, n, NUMS);
            for (k = 0; k < barys; k++)
                After(t, o, bary[k], n, NUMS);
            barys = 0;
            kill = n;
        }
        if (t->I[n].Op == I_BARY && barys < 4 * SH_LINKS)
            bary[barys++] = n;
        for (k = 0; k < u->Dsts; k++) {
            o->Writer[u->Dst[k]] = (unsigned short)(n + 1);
            o->Reader[u->Dst[k]] = 0;
        }
        for (k = 0; k < u->Srcs; k++) {
            const U32 r = u->Src[k];

            if (Has(u->Dst, u->Dsts, r))        /* whoever writes it next comes after this one as a writer */
                continue;
            reads++;
            o->RWho[reads] = (unsigned short)n;
            o->RNext[reads] = o->Reader[r];
            o->Reader[r] = (unsigned short)reads;
        }
    }
    if (t->Err)
        return;
    for (n = t->N; n-- > 0;) {                  /* the longest way from here to the end */
        o->Way[n] = 1;
        for (e = o->Head[n]; e != 0; e = o->Next[e]) {
            const U32 w = o->Way[o->To[e]] + 1 + (o->Num[e] < NUMS ? Late(t, n, o->To[e], o->Num[e]) : 0);

            if (w > o->Way[n])
                o->Way[n] = w;
        }
    }
    for (done = 0; done < t->N; done++) {
        U32 best = t->N, when = 0, seen = 0;

        while (o->Gone[first])
            first++;
        for (n = first; n < t->N && seen < WINDOW; n++) {
            U32 at;

            if (o->Gone[n])
                continue;
            seen++;
            if (o->Wait[n] != 0 || (t->I[n].Op == I_END && done + 1 != t->N))
                continue;
            at = o->Start[n] > now ? o->Start[n] : now;
            if (best == t->N || at < when || (at == when && o->Way[n] > o->Way[best])) {
                best = n;
                when = at;
            }
        }
        if (best == t->N) {                     /* cannot be: the first one that is left waits for nobody */
            Fail(t, SH_BAD);
            return;
        }
        o->Gone[best] = 1;
        o->Out[done] = t->I[best];
        now = when + 1;
        for (e = o->Head[best]; e != 0; e = o->Next[e]) {
            const U32 m = o->To[e];

            o->Wait[m]--;
            if (o->Num[e] < NUMS) {
                const U32 g = now + Late(t, best, m, o->Num[e]);

                if (g > o->Start[m])
                    o->Start[m] = g;
            }
        }
    }
    for (n = 0; n < t->N; n++)
        t->I[n] = o->Out[n];
}

static void MoveSlot(unsigned short *Slot, const unsigned char *Now)
{
    if (*Slot != NOWHERE)
        *Slot = Now[*Slot / 4];
}

/* groups of four numbers that are not needed at the same time share a register: with fewer registers the chip works on more pixels at once */
static void Pack(TR *t)
{
    U32 first[REGS / 4], last[REGS / 4], free_[REGS / 4], g, n, k, r, top = 0;
    unsigned char now[REGS / 4];
    USE u;

    for (g = 0; g < REGS / 4; g++) {
        first[g] = ~0u;
        last[g] = 0;
        free_[g] = 0;                   /* from this instruction on nobody has the register */
        now[g] = SH_NONE;
    }
    for (n = 0; n < t->N; n++) {        /* times: 2 * n + 1 reading, 2 * n + 2 writing */
        Uses(&t->I[n], &u);
        for (k = 0; k < u.Srcs; k++) {
            if (u.Src[k] < REGS) {
                g = u.Src[k] / 4;
                if (first[g] == ~0u)
                    first[g] = 2 * n + 1;
                last[g] = 2 * n + 1;
            }
        }
        for (k = 0; k < u.Dsts; k++) {
            if (u.Dst[k] < REGS) {
                g = u.Dst[k] / 4;
                if (first[g] == ~0u)
                    first[g] = 2 * n + 2;
                if (last[g] < 2 * n + 2)
                    last[g] = 2 * n + 2;
            }
        }
    }
    for (k = 0; k < 16; k++) {
        if (t->Out[k] != NOWHERE) {
            last[t->Out[k] / 4] = ~0u - 1;
            if (first[t->Out[k] / 4] == ~0u)
                first[t->Out[k] / 4] = 2 * t->N;
        }
        if (!t->Pixel && t->In[k] != NOWHERE) {         /* the chip fills them before the start: they keep their places */
            g = t->In[k] / 4;
            now[g] = (unsigned char)(4 * g);
            free_[g] = last[g];
            if (g + 1 > top)
                top = g + 1;
        }
    }
    if (t->Pixel) {
        now[0] = 0;
        free_[0] = last[0];
        top = 1;
    }
    for (;;) {                          /* by the time of their first use */
        g = REGS / 4;
        for (k = 0; k < REGS / 4; k++) {
            if (now[k] == SH_NONE && first[k] != ~0u && (g == REGS / 4 || first[k] < first[g]))
                g = k;
        }
        if (g == REGS / 4)
            break;
        for (r = 0; r < CHIPREGS / 4 && free_[r] >= first[g]; r++) {
        }
        if (r == CHIPREGS / 4) {
            Fail(t, SH_BIG);
            return;
        }
        now[g] = (unsigned char)(4 * r);
        free_[r] = last[g];
        if (r + 1 > top)
            top = r + 1;
    }
    for (n = 0; n < t->N; n++) {
        INS *i = &t->I[n];

        for (k = 0; k < i->N; k++) {
            if (i->S[k].File == F_REG && i->S[k].Num < REGS)
                i->S[k].Num = (unsigned short)(now[i->S[k].Num / 4] + (i->S[k].Num & 3));
        }
        if (KIND(i->Op) != 0 && i->Op != I_F2S && i->Dst < REGS)
            i->Dst = (unsigned short)(now[i->Dst / 4] + (i->Dst & 3));
    }
    for (k = 0; k < 16; k++)
        MoveSlot(&t->Out[k], now);
    t->Next = 4 * top;
}

/*
 * Numbers that no pixel reads any more do not have to be worked out at the corners and sent along. But only from the end:
 * the chip lays component c of a link at its place + c, whatever the mask leaves out before it (Mesa does the same,
 * ir3_compiler_nir.c, pack_inlocs). Until 1.0.57 "only w" was read at place 0: the opacity of the desktop's acrylic was 0.
 */
static void Links(TR *t)
{
    SH_PROGRAM *p = t->P;
    unsigned char used[4 * SH_LINKS], now[4 * SH_LINKS], was[SH_LINKS], mask[SH_LINKS];
    U32 n, k, c, size = 0;

    if (!t->Pixel)
        return;
    Zero(used, sizeof(used));
    for (k = 0; k < SH_LINKS; k++) {
        was[k] = p->Link[k];
        mask[k] = p->LinkMask[k];
    }
    for (n = 0; n < t->N; n++) {
        if (t->I[n].Op == I_BARY)
            used[t->I[n].S[0].Num] = 1;
    }
    /* the places were given out in the order of the links and their components: this keeps it */
    for (n = 0; n < p->LinkSize; n++) {
        for (k = 0; k < SH_LINKS; k++) {
            U32 at = was[k], left = 0, first = size;

            if (at != n || mask[k] == 0)
                continue;
            for (c = 0; c < 4; c++) {
                if (!(mask[k] >> c & 1))
                    continue;
                if (used[at]) {
                    now[at] = (unsigned char)(first + c);
                    left = c + 1;
                }
                at++;
            }
            n = at - 1;
            size = first + left;
            p->LinkMask[k] = (unsigned char)((1u << left) - 1);
            p->Link[k] = (unsigned char)(left ? first : SH_NONE);
            break;
        }
    }
    p->LinkSize = size;
    for (n = 0; n < t->N; n++) {
        if (t->I[n].Op == I_BARY)
            t->I[n].S[0].Num = now[t->I[n].S[0].Num];
    }
}

static void Shorten(TR *t)
{
    U32 n, k;

    for (n = 0; n < 12; n++) {
        int less;

        Forward(t);
        less = Sweep(t);
        less |= Direct(t);
        less |= Sweep(t);
        if (!less)
            break;
    }
    Links(t);
    Order(t);
    Pack(t);
    t->P->Samplers = 0;                 /* a texture that is read for nothing is not read any more */
    for (n = 0, k = t->N; n < t->N; n++) {
        if (t->I[n].Op == I_BARY) {
            t->I[n].Last = 0;
            k = n;
        }
        if (KIND(t->I[n].Op) == 5 && !ALONE(t->I[n].Op))
            t->P->Samplers |= 1u << t->I[n].Samp;
    }
    if (k < t->N)
        t->I[k].Last = 1;               /* (ei): the chip may forget the corners' values after this one */
}

/* ---- waiting times, flags and the final words ---- */

typedef struct _WAIT {
    int           Ready[NUMS];          /* cycle from which a normal instruction may read the number; -1000 = long ago */
    unsigned char Ss[NUMS], Sy[NUMS];   /* result of a slow instruction (cat4 / cat5) still on its way */
    unsigned char Used[NUMS];           /* a slow instruction may still read it */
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
    const U32 dst = i->Dst == P0 ? 248 : i->Dst == A0 ? 244 : i->Dst & 255;
    U64 lo = 0, hi = 0;

    switch (KIND(i->Op)) {
    case 0:
        hi = (U64)(i->Op & 15) << 23;
        if (i->Op == I_NOP)
            hi |= (U64)i->Imm << 8;
        break;
    case 1:
        hi = 1u << 29 | dst;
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
        hi = 2u << 29 | 1u << 20 | (U32)(i->Op & 63) << 21 | dst | (U32)i->Sat << 10 | (U32)i->Cond << 16 | (U32)i->Last << 15;
        break;
    case 3:
        lo = Src3(&i->S[0]) | (U64)i->S[0].Neg << 14 | (U64)Src3(&i->S[2]) << 16 | (U64)i->S[1].Neg << 30 | (U64)i->S[2].Neg << 31;
        hi = 3u << 29 | (U32)(i->Op & 15) << 23 | (U32)i->S[1].Num << 15 | dst | (U32)i->Sat << 10;
        break;
    case 4:
        lo = Src2(&i->S[0]);
        hi = 4u << 29 | 1u << 20 | (U32)(i->Op & 63) << 21 | dst;
        break;
    default:
        lo = 1 | (U64)i->S[0].Num << 1 | (i->N > 1 ? (U64)i->S[1].Num << 9 : 0) | (U64)i->Samp << 21 | (U64)i->Samp << 25;
        hi = 5u << 29 | (U32)(i->Op & 31) << 22 | (U32)i->Three << 16 | 1u << 12 | (U32)i->Mask << 8 | dst;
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

static void Finish(TR *t)
{
    static WAIT w;                      /* callers take turns */
    U32 n, k, top = 0;

    Zero(&w, sizeof(w));
    for (k = 0; k < NUMS; k++)
        w.Ready[k] = -1000;
    for (n = 0; n < t->N; n++) {
        INS *i = &t->I[n];
        const U32 kind = KIND(i->Op);
        U32 wait = 0, end = i->Op == I_END;
        U64 flags = 0;
        USE u;

        Uses(i, &u);
        for (k = 0; k < u.Srcs; k++) {
            const int ready = w.Ready[u.Src[k]] + (int)Gap(i, u.Src[k]);

            if (w.Ss[u.Src[k]])
                flags |= SS;
            if (w.Sy[u.Src[k]])
                flags |= SY;
            if (ready > w.Now + (int)wait)
                wait = (U32)(ready - w.Now);
        }
        for (k = 0; k < u.Dsts; k++) {
            if (w.Ss[u.Dst[k]] || w.Used[u.Dst[k]])
                flags |= SS;
            if (w.Sy[u.Dst[k]])
                flags |= SY;
        }
        if (end) {                      /* everything has to be there */
            for (k = 0; k < NUMS; k++)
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
        for (k = 0; k < u.Srcs; k++) {
            if (kind >= 4)
                w.Used[u.Src[k]] = 1;
            if (u.Src[k] < REGS && u.Src[k] > top)
                top = u.Src[k];
        }
        for (k = 0; k < u.Dsts; k++) {
            w.Ready[u.Dst[k]] = kind >= 4 ? -1000 : w.Now - 1 + 1;
            w.Ss[u.Dst[k]] = kind == 4;
            w.Sy[u.Dst[k]] = kind == 5;
            if (u.Dst[k] < REGS && u.Dst[k] > top)
                top = u.Dst[k];
        }
    }
    t->P->Regs = top / 4 + 1;
    for (k = 0; k < 4 || (t->P->Count & 3) != 0; k++)
        Emit(t, 0);
}

static unsigned char Final(U32 Num)     /* after Pack */
{
    return (unsigned char)(Num == NOWHERE ? SH_NONE : Num);
}

/* pixel programs before model 3: the chip has no fog of its own, so it is mixed in at the end */
static void MixFog(TR *t)
{
    const U32 c = t->Out[0];
    SRC f, d;
    U32 k;

    if (c == NOWHERE)
        return;
    t->Scratch = 0;
    if (t->Fog == SH_FOG_CORNER) {
        f = Reg(Some(t, 1));
        Two(t, I_MAX, f.Num, Reg(t->FogIn), Reg(t->FogIn))->Sat = 1;
    } else {
        d = Reg(t->FogIn + 3);
        if (!(t->Fog & SH_FOG_W))
            d = Tmp2(t, I_MUL, Reg(t->FogIn + 2), Tmp1(t, I_RCP, d));
        f = Reg(Some(t, 1));
        if ((t->Fog & SH_FOG_KIND) == SH_FOG_LINEAR) {
            Mad(t, f.Num, d, Own(t, SH_FOG_NUM, 0), Own(t, SH_FOG_NUM, 1))->Sat = 1;
        } else {                        /* 2 to the power of -(d * n), or of -(d * n)^2 */
            d = Tmp2(t, I_MUL, d, Own(t, SH_FOG_NUM, 0));
            if ((t->Fog & SH_FOG_KIND) == SH_FOG_EXP2)
                d = Tmp2(t, I_MUL, d, d);
            d = Tmp1(t, I_EXP2, Tmp1(t, I_ABSNEG, Neg(d)));
            Two(t, I_MAX, f.Num, d, d)->Sat = 1;
        }
    }
    for (k = 0; k < 3; k++) {
        const SRC own = Own(t, SH_FOG_COLOR, k);
        const U32 v = Some(t, 1);

        Two(t, I_MAX, v, Reg(c + k), Reg(c + k))->Sat = 1;
        Mad(t, c + k, Tmp2(t, I_ADD, Reg(v), Neg(own)), f, own);
    }
}

int ShTranslate(const unsigned int *Tokens, unsigned int Words, const SH_STATE *State, SH_PROGRAM *Out)
{
    static TR work;                     /* big; callers take turns */
    static U32 newer[6000];
    TR *t = &work;
    U32 at, k, top, deep = 0, other;

    Zero(t, sizeof(*t));
    Zero(Out, sizeof(*Out));
    t->T = Tokens;
    t->Words = Words;
    t->P = Out;
    if (Words >= 2 && ((Tokens[0] & 0xFFFFFF00u) == 0xFFFE0100u || (Tokens[0] & 0xFFFFFF00u) == 0xFFFF0100u)) {
        const int e = ShUpgrade(Tokens, Words, State, newer, sizeof(newer) / sizeof(newer[0]), &Words);

        if (e != SH_OK)
            return e;
        t->T = Tokens = newer;
        t->Words = Words;
    }
    if (Words < 2 || ((Tokens[0] & 0xFFFEFF00u) != 0xFFFE0200u && (Tokens[0] & 0xFFFEFFFFu) != 0xFFFE0300u))
        return SH_BAD;
    t->Pixel = Tokens[0] >> 16 == 0xFFFF;
    t->New = (Tokens[0] & 0xFF00) == 0x300;
    t->State = State;
    for (k = 0; k < 32; k++)
        t->Temp[k] = NOWHERE;
    for (k = 0; k < 16; k++)
        t->In[k] = t->Out[k] = t->OutKey[k] = NOWHERE;
    for (k = 0; k < 8; k++)
        t->Tex[k] = NOWHERE;
    for (k = 0; k < LEVELS; k++)
        t->Level[k] = NOWHERE;
    for (k = 0; k < 256; k++)
        t->Where[k] = 0xFFFF;
    for (k = 0; k < SH_LINKS; k++) {
        Out->Link[k] = SH_NONE;
        Out->Key[k] = (unsigned char)(t->New ? 0 : k < 8 ? SH_KEY(5, k) : k < 10 ? SH_KEY(10, k - 8) : SH_KEY(11, 0));       /* texture coordinates, colours, fog */
    }
    Out->Key[SH_LINK_PLACE] = SH_KEY_PLACE;
    for (k = 0; k < 4; k++)
        Out->Color[k] = SH_NONE;
    Out->Position = Out->PointSize = Out->Depth = SH_NONE;
    t->Addr = t->Pred = t->Act = t->FogIn = t->Spot = NOWHERE;
    t->Fog = State && t->Pixel && !t->New ? State->Fog : SH_FOG_NONE;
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

        if (op == 0xFFFE || op == 81 || op == 31 || op == 47 || op == 48)
            continue;
        if ((op == 27 || op == 38) && len != 0 && INDEX(Tokens[at + len]) < 16 && !t->DefdI[INDEX(Tokens[at + len])])
            Out->Ints |= 1u << INDEX(Tokens[at + len]);
        if (op == 27 || op == 38 || op == 40 || op == 41) {     /* one group for each level of if and loop */
            if (deep >= LEVELS) {
                Fail(t, SH_BIG);
                return t->Err;
            }
            (void)Group(t, &t->Level[deep++]);
            (void)Group(t, &t->Act);
        } else if ((op == 29 || op == 39 || op == 43) && deep > 0) {
            deep--;
        }
        for (k = at + 1; k <= at + len; k++) {
            const U32 s = Tokens[k], n = INDEX(s);

            if (!(s & 0x80000000u))
                continue;
            if (TYPE(s) == R_TEMP && n < 32)
                (void)Group(t, &t->Temp[n]);
            if (TYPE(s) == R_PRED && n == 0)
                (void)Group(t, &t->Pred);
            if (TYPE(s) == R_MISC && n == 0)
                (void)Group(t, &t->Spot);
            if (TYPE(s) == R_MISC && n == 1)
                Out->Faces = 1;
            if (k != at + 1 || op == 65)
                continue;
            if (t->New && !t->Pixel) {  /* o#; all of them if one is chosen by an index */
                for (other = 0; other < 12 && TYPE(s) == R_TEXOUT; other++) {
                    if (other == n || ((s >> 13 & 1) && t->OutKey[other] != NOWHERE))
                        (void)Group(t, &t->Out[other]);
                }
                if (TYPE(s) == R_ADDR && n == 0)
                    (void)Group(t, &t->Addr);
                continue;
            }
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
    if (t->Spot != NOWHERE)
        Find(t);
    for (at = 1; Tokens[at] != 0xFFFF && !t->Err;) {
        const U32 on = Flow(t, at);

        if (on == 0)
            Translate(t, at);
        at = on != 0 ? on : at + 1 + Length(t, at);
    }
    if (t->Deep != 0)
        Fail(t, SH_BAD);
    if (t->Fog)
        MixFog(t);
    for (k = 4; k < 6 && !t->Pixel && !t->New; k++) {   /* colours reach the pixels only as 0..1; fog is limited there (MixFog) */
        if (t->Out[k] != NOWHERE) {
            for (at = 0; at < 4; at++)
                Two(t, I_MAX, t->Out[k] + at, Reg(t->Out[k] + at), Reg(t->Out[k] + at))->Sat = 1;
        }
    }
    if (t->Err)
        return t->Err;
    Put(t, I_END, SH_NONE)->N = 0;
    Shorten(t);
    if (t->Err)
        return t->Err;
    if (t->Pixel) {
        for (k = 0; k < 4; k++)
            Out->Color[k] = Final(t->Out[k]);
        Out->Depth = Final(t->Out[4]);
    } else if (t->New) {
        for (k = 0, top = 0; k < 12; k++) {
            if (t->OutKey[k] == SH_KEY(0, 0)) {
                Out->Position = Final(t->Out[k]);
            } else if (t->OutKey[k] == SH_KEY(4, 0)) {
                Out->PointSize = Final(t->Out[k]);
            } else if (t->OutKey[k] != NOWHERE && top < SH_LINK_PLACE) {
                Out->Key[top] = (unsigned char)t->OutKey[k];
                Out->Link[top++] = Final(t->Out[k]);
            }
        }
        Out->Link[SH_LINK_PLACE] = Out->Position;
    } else {
        Out->Position = Final(t->Out[0]);
        Out->PointSize = Final(t->Out[2]);
        for (k = 0; k < 8; k++)
            Out->Link[SH_LINK_TEX(k)] = Final(t->Out[8 + k]);
        for (k = 0; k < 2; k++)
            Out->Link[SH_LINK_COL(k)] = Final(t->Out[4 + k]);
        Out->Link[SH_LINK_FOG] = Final(t->Out[1]);
        Out->Link[SH_LINK_PLACE] = Out->Position;
    }
    Finish(t);
    /* results and inputs count as used registers too */
    top = t->Next / 4;
    if (Out->Regs < top)
        Out->Regs = top;
    for (k = 0; k < t->N; k++) {
        if (t->I[k].Op == I_F2S)
            Out->Half = 1;
    }
    return t->Err;
}

/* ---- the position alone, for the processor ---- */

enum { O_ALL, O_DOT3, O_DOT4, O_ONE, O_THREE };         /* which components of the sources an instruction reads */

static int PlaceKind(U32 Op)                            /* -1 = not one that is calculated here */
{
    switch (Op) {
    case 1: case 2: case 3: case 4: case 5: case 10: case 11: case 12: case 13: case 18: case 19: case 34: case 35: case 46: return O_ALL;
    case 8:                         return O_DOT3;
    case 9:                         return O_DOT4;
    case 6: case 7:                 return O_ONE;
    case 36:                        return O_DOT3;      /* nrm: and those that it writes */
    case 33:                        return O_THREE;     /* crs */
    default:                        return -1;
    }
}

void ShPlaceFind(const unsigned int *Tokens, unsigned int Words, SH_PLACE *P)
{
    static unsigned short at_[4096];                    /* callers take turns */
    static unsigned char  inside_[4096];
    unsigned char live[33] = {0};                       /* r0..r31, a0: bit per component */
    U32  at, n = 0, deep = 0, k, c, pos = 15;

    Zero(P, sizeof(*P));
    if (Words < 2 || (Tokens[0] & 0xFFFFFF00u) != 0xFFFE0200u)
        return;
    for (at = 1; at < Words && Tokens[at] != 0xFFFF; at += 1 + LengthOf(Tokens, at)) {
        const U32 op = Tokens[at] & 0xFFFF;

        if (at + LengthOf(Tokens, at) >= Words)
            return;
        if (op == 81) {
            union { U32 U; float F; } v;

            if (P->Defs == SH_PLACE_DEFS)
                return;
            P->Def[P->Defs].Number = INDEX(Tokens[at + 1]);
            for (k = 0; k < 4; k++) {
                v.U = Tokens[at + 2 + k];
                P->Def[P->Defs].Num[k] = v.F;
            }
            P->Defs++;
        }
        if (op == 0 || op == 31 || op == 81 || op == 47 || op == 48 || op == 0xFFFE)
            continue;
        if ((op >= 25 && op <= 30) || op == 38 || op == 39 || op == 44 || op == 45 || op == 96)
            return;                                     /* loops and calls */
        if (op == 40 || op == 41) {
            deep++;
            continue;
        }
        if (op == 42)
            continue;
        if (op == 43) {
            deep--;
            continue;
        }
        if (n == 4096)
            return;
        at_[n] = (unsigned short)at;
        inside_[n++] = deep != 0;
    }
    /* from the end to the start: who writes what is still wanted? */
    while (n-- > 0) {
        const U32 tok = Tokens[at_[n]], op = tok & 0xFFFF, d = Tokens[at_[n] + 1], mask = d >> 16 & 15, ty = TYPE(d), num = INDEX(d), end = at_[n] + 1 + LengthOf(Tokens, at_[n]);
        U32 want;
        int kind;

        if (ty == R_RAST && num == 0)
            want = pos & mask;
        else if (ty == R_TEMP && num < 32)
            want = live[num] & mask;
        else if (ty == R_ADDR && num == 0)
            want = live[32] & mask;
        else
            want = 0;
        if (want == 0)
            continue;
        kind = PlaceKind(op);
        if (kind < 0 || inside_[n] || (tok >> 28 & 1) || P->Count == SH_PLACE_MAX) {
            P->Count = 0;                               /* a branch decides about it, or it is not known here */
            return;
        }
        if (ty == R_RAST)
            pos &= ~want;
        else
            live[ty == R_ADDR ? 32 : num] &= (unsigned char)~want;
        P->At[P->Count++] = at_[n];
        for (at = at_[n] + 2; at < end; at++) {
            const U32 s = Tokens[at], r = INDEX(s);
            U32 need = kind == O_ALL ? want : kind == O_ONE ? 1 : kind == O_DOT4 ? 15 : 7, got = 0;

            if (op == 36)
                need |= want;
            for (c = 0; c < 4; c++) {
                if (need >> c & 1)
                    got |= 1u << (s >> (16 + 2 * c) & 3);
            }
            if (TYPE(s) == R_TEMP && r < 32) {
                live[r] |= (unsigned char)got;
            } else if (TYPE(s) == R_CONST) {
                if (s >> 13 & 1) {                      /* c[n + a0.x] */
                    if (++at >= end || TYPE(Tokens[at]) != R_ADDR) {
                        P->Count = 0;
                        return;
                    }
                    live[32] |= (unsigned char)(1u << (Tokens[at] >> 16 & 3));
                }
            } else if (TYPE(s) != R_INPUT || r >= 16) {
                P->Count = 0;
                return;
            }
        }
    }
    if (pos != 0)                                       /* a part of it is never written */
        P->Count = 0;
}

static float Root(float V)                              /* 1 / square root, V > 0 */
{
    union { U32 U; float F; } x;
    U32 k;

    x.F = V;
    x.U = 0x5F3759DF - (x.U >> 1);
    for (k = 0; k < 4; k++)
        x.F = x.F * (1.5f - 0.5f * V * x.F * x.F);
    return x.F;
}

/* are two numbers so close that the chip, which rounds a little differently, may decide the other way? */
static int Close(float A, float B)
{
    const float d = A > B ? A - B : B - A, a = A < 0 ? -A : A;

    return d <= 1e-5f * (a > 1.0f ? a : 1.0f);
}

static float Down(float V)                              /* the next lower whole number */
{
    int n;

    if (!(V > -8388608.0f && V < 8388608.0f))
        return V;
    n = (int)V;
    return (float)n > V ? (float)(n - 1) : (float)n;
}

int ShPlace(const SH_PLACE *P, const unsigned int *Tokens, float (*In)[4], const float (*Consts)[4], float *Position)
{
    float r[33][4], s[3][4], o[4];                      /* what is read was written before: ShPlaceFind has seen to it, or it is an error of the program */
    U32   n, k, c;

    if (P->Count == 0)
        return 0;
    Zero(r, sizeof(r));
    for (n = P->Count; n-- > 0;) {                      /* they were found from the end to the start */
        const U32 at = P->At[n], tok = Tokens[at], op = tok & 0xFFFF, d = Tokens[at + 1], mask = d >> 16 & 15, end = at + 1 + LengthOf(Tokens, at);
        float *to = TYPE(d) == R_RAST ? Position : r[TYPE(d) == R_ADDR ? 32 : INDEX(d)], v;
        U32 a = at + 2;

        for (k = 0; k < 3 && a < end; k++, a++) {
            const U32 q = Tokens[a], mod = q >> 24 & 15;
            const float *from;

            if (TYPE(q) == R_TEMP) {
                from = r[INDEX(q)];
            } else if (TYPE(q) == R_INPUT) {
                from = In[INDEX(q)];
            } else {
                int i = (int)INDEX(q);

                if (q >> 13 & 1)
                    i += (int)r[32][Tokens[++a] >> 16 & 3];
                if (i < 0 || i > 255)
                    return 0;
                from = Consts[i];
                for (c = 0; c < P->Defs; c++) {
                    if (P->Def[c].Number == (U32)i)
                        from = P->Def[c].Num;
                }
            }
            for (c = 0; c < 4; c++) {
                v = from[q >> (16 + 2 * c) & 3];
                if ((mod == 11 || mod == 12) && v < 0)
                    v = -v;
                s[k][c] = mod == 1 || mod == 12 ? -v : v;
            }
        }
        for (c = 0; c < 4; c++) {
            const float x = s[0][c], y = s[1][c], z = s[2][c];

            switch (op) {
            case 1:  o[c] = x; break;
            case 2:  o[c] = x + y; break;
            case 3:  o[c] = x - y; break;
            case 4:  o[c] = x * y + z; break;
            case 5:  o[c] = x * y; break;
            case 6:  if (s[0][0] == 0) return 0; o[c] = 1.0f / s[0][0]; break;
            case 7:  v = s[0][0] < 0 ? -s[0][0] : s[0][0]; if (!(v > 0)) return 0; o[c] = Root(v); break;
            case 8:  o[c] = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2]; break;
            case 9:  o[c] = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2] + s[0][3] * s[1][3]; break;
            case 10: o[c] = x < y ? x : y; break;
            case 11: o[c] = x > y ? x : y; break;
            case 12: case 13:
                if ((mask >> c & 1) && Close(x, y))
                    return 0;
                o[c] = (x < y) == (op == 12) ? 1.0f : 0.0f;
                break;
            case 18: o[c] = x * (y - z) + z; break;
            case 19:
                if ((mask >> c & 1) && Close(x, Down(x + 0.5f)))
                    return 0;
                o[c] = x - Down(x);
                break;
            case 33: { const U32 p = (c + 1) % 3, q = (c + 2) % 3; o[c] = s[0][p] * s[1][q] - s[0][q] * s[1][p]; break; }
            case 34:
                if ((mask >> c & 1) && x != 0 && Close(x, 0))
                    return 0;
                o[c] = x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f;
                break;
            case 35: o[c] = x < 0 ? -x : x; break;
            case 36: v = s[0][0] * s[0][0] + s[0][1] * s[0][1] + s[0][2] * s[0][2]; if (!(v > 0)) return 0; o[c] = x * Root(v); break;
            case 46:
                if ((mask >> c & 1) && Close(x + 0.5f, Down(x + 1.0f)))
                    return 0;
                o[c] = Down(x + 0.5f);
                break;
            default: return 0;
            }
            if (d >> 20 & 1)
                o[c] = o[c] > 0 ? (o[c] < 1.0f ? o[c] : 1.0f) : 0.0f;
        }
        for (c = 0; c < 4; c++) {
            if (mask >> c & 1)
                to[c] = o[c];
        }
    }
    for (c = 0; c < 4; c++) {
        if (!(Position[c] > -1e9f && Position[c] < 1e9f))      /* also: not a number */
            return 0;
    }
    return 1;
}
