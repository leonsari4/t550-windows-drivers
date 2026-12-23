/*
 * sm2.h - translates the small programs of Direct3D (shader model 1 to 3) into programs for the Adreno 306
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

/*
 * What a vertex program gives to a pixel program: places in the lists below. Before model 3 each of them has a fixed
 * meaning; programs of model 3 number their values as they like and give them names, so the lists fit together by Key.
 */
#define SH_LINK_TEX(n)  (n)             /* 0..7 */
#define SH_LINK_COL(n)  (8 + (n))       /* 0..1 */
#define SH_LINK_FOG     10
#define SH_LINK_PLACE   11              /* the position itself: for fog that goes by the depth */
#define SH_LINKS        12
#define SH_KEY(Usage, Index) ((Usage) << 4 | (Index))        /* D3DDECLUSAGE */
#define SH_KEY_PLACE    0xFF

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
    unsigned char      Key[SH_LINKS];
    unsigned int       LinkSize;        /* pixel program: numbers read per corner */
    /* pixel program */
    unsigned char      Color[4], Depth;
    unsigned char      Kills;           /* can drop pixels */
    unsigned int       Samplers;        /* bit per texture */
    unsigned char      SamplerKind[16]; /* 2 = flat, 3 = cube, 4 = volume (D3DSTT_*) */
    /* what it needs to know from SH_STATE */
    unsigned char      Faces;           /* which side of a triangle it is drawn on */
    unsigned int       Ints;            /* bit per whole-number constant that decides how often a loop runs */
} SH_PROGRAM;

/* constants of pixel programs that the driver fills in by itself: Direct3D's own end at 223 */
#define SH_OWN_CONSTS   224
#define SH_BUMP         224             /* + 2 * stage: its bump matrix 00, 01, 10, 11; the next one: scale and offset of the brightness */
#define SH_TEX_SIZE     224             /* + texture (model 2.x and 3, where there are no bump matrices): width, height */
#define SH_VIEW         242             /* from the position to the place on the screen: factor and offset for x, for y */
#define SH_FOG_COLOR    240
#define SH_FOG_NUM      241             /* linear: how much per unit, and at 0; else x = the density as the program wants it */

/* what a program has to know about the state that it is drawn with; each combination is translated by itself */
typedef struct _SH_STATE {
    unsigned int Cube;                  /* bit per texture: pixel programs of model 1 do not say which kind it is */
    unsigned int Fog;                   /* pixel programs before model 3: SH_FOG_* */
    unsigned int Back;                  /* not 0: the back side of the triangles */
    unsigned int Divide;                /* bit per texture: pixel programs before 1.4 divide its coordinates by the fourth one */
    int          Int[16][4];            /* whole-number constants i#, as far as Ints names them */
} SH_STATE;

#define SH_FOG_NONE     0
#define SH_FOG_CORNER   1               /* the corner program says how much of the colour is left */
#define SH_FOG_LINEAR   2               /* worked out from the depth */
#define SH_FOG_EXP      3
#define SH_FOG_EXP2     4
#define SH_FOG_KIND     7
#define SH_FOG_W        8               /* + : from the distance (w) instead */

/* Tokens: the program as Direct3D gives it, Words = its length; State: NULL = nothing special */
int ShTranslate(const unsigned int *Tokens, unsigned int Words, const SH_STATE *State, SH_PROGRAM *Out);

/* sm1.c: programs of model 1 as model 2. Got: words of the result */
int ShUpgrade(const unsigned int *Tokens, unsigned int Words, const SH_STATE *State, unsigned int *Out, unsigned int Max, unsigned int *Got);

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
