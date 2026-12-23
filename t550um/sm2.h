/*
 * sm2.h - translates the small programs of Direct3D (shader model 2.0 and 2.x) into programs for the Adreno 306
 *
 * Plain C without Windows headers: the same file runs on the PC, where every translated program is compared with
 * the original (scratch chk/sm2test).
 */
#ifndef T550_SM2_H
#define T550_SM2_H

#define SH_MAX_CODE     2048            /* instructions of the chip */
#define SH_MAX_CONST    288             /* constants of 4 numbers */
#define SH_NONE         0xFF            /* no register */

#define SH_CONST_NUM    0xFFFF          /* the constant is a fixed number, not one of the program's */
#define SH_CONST_BOOL   0x1000          /* + n: on/off constant n of the program, as four times 1.0 or 0.0 */

/* why a program could not be translated */
#define SH_OK           0
#define SH_BAD          1               /* not a valid program */
#define SH_LATER        2               /* uses something that this translator does not know yet */
#define SH_BIG          3               /* too many registers, constants or instructions */

/* what a vertex program gives to a pixel program: numbers of Direct3D */
#define SH_LINK_TEX(n)  (n)             /* 0..7 */
#define SH_LINK_COL(n)  (8 + (n))       /* 0..1 */
#define SH_LINK_FOG     10
#define SH_LINKS        11

typedef struct _SH_PROGRAM {
    unsigned long long Code[SH_MAX_CODE];
    unsigned int       Count;           /* instructions, filled up to a multiple of 4 */
    unsigned int       Regs;            /* full registers in use */
    unsigned int       Half;            /* half registers in use */
    /* constants: where each one comes from */
    unsigned int       Consts;
    struct {
        unsigned short From;            /* number of the program's constant, or SH_CONST_NUM */
        unsigned int   Num[4];
    } Const[SH_MAX_CONST];
    /* vertex program: input registers, position, point size (register = 4 * number + component) */
    unsigned int       Inputs;
    struct {
        unsigned char Usage, Index, Reg;
        unsigned char Number;           /* of the input in the program: v# */
    } Input[16];
    unsigned char      Position, PointSize;
    unsigned char      Link[SH_LINKS];  /* vertex program: register that holds it; pixel program: first place of its
                                           components among the values that are read, SH_NONE = not used */
    unsigned char      LinkMask[SH_LINKS];
    unsigned int       LinkSize;        /* pixel program: numbers read per corner */
    /* pixel program */
    unsigned char      Color[4], Depth;
    unsigned char      Kills;           /* can drop pixels */
    unsigned int       Samplers;        /* bit per texture */
    unsigned char      SamplerKind[16]; /* 2 = flat, 3 = cube, 4 = volume (D3DSTT_*) */
} SH_PROGRAM;

/* Tokens: the program as Direct3D gives it, Words = its length */
int ShTranslate(const unsigned int *Tokens, unsigned int Words, SH_PROGRAM *Out);

/*
 * Where on the screen do the corners end up? For small drawings the processor works this out itself: only with the
 * instructions of a vertex program that lead to the position.
 */
#define SH_PLACE_MAX    96              /* most of these instructions */
#define SH_PLACE_DEFS   12

typedef struct _SH_PLACE {
    unsigned int   Count;               /* 0 = cannot be worked out (branches, rare instructions, too long) */
    unsigned short At[SH_PLACE_MAX];    /* where they begin in the program */
    unsigned int   Defs;
    struct {
        unsigned int Number;
        float        Num[4];
    } Def[SH_PLACE_DEFS];
} SH_PLACE;

void ShPlaceFind(const unsigned int *Tokens, unsigned int Words, SH_PLACE *P);

/* In: inputs v#, Consts: constants c#; 0 = no result */
int ShPlace(const SH_PLACE *P, const unsigned int *Tokens, float (*In)[4], const float (*Consts)[4], float *Position);

#endif
