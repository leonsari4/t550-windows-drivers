/*
 * t550look.h - a record of everything that Windows' desktop draws, to find drawings that come out wrong on the real chip.
 * The app (t550info.c) makes the memory "Global\T550Look" and asks for a record; the Direct3D part (t550um/look.c) in dwm.exe
 * writes into it. Behind the head follow entries, each with its length. Without such a request nothing of this runs.
 */
#ifndef T550_LOOK_H
#define T550_LOOK_H

#define T550_LOOK_NAME      L"Global\\T550Look"
#define T550_LOOK_MAGIC     0x4B4F4F4Cu                 /* "LOOK" */
#define T550_LOOK_VERSION   1
#define T550_LOOK_BYTES     0x2000000u                  /* 32 MB; only what is written takes real memory */

#define T550_LOOK_IDLE      0                           /* State */
#define T550_LOOK_RECORD    1
#define T550_LOOK_FULL      2                           /* no room left: the end is missing */

typedef struct _T550_LOOK {
    unsigned int Magic, Version, Bytes;                 /* Bytes: of the whole memory */
    volatile long State;
    volatile long Used;                                 /* the next entry begins here */
    volatile long Frame;                                /* pictures shown while recording */
    volatile long Draws;
    volatile long Part;                                 /* counted up by the app: 1 = Start menu, 2 = Action Center */
    volatile long Opened;                               /* the desktop has found the memory so many times */
    unsigned int Rest[7];
} T550_LOOK;

#define T550_LOOK_PROGRAM   0x474F5250u                 /* "PROG" */
#define T550_LOOK_DRAW      0x57415244u                 /* "DRAW" */
#define T550_LOOK_GRID      0x44495247u                 /* "GRID" */
#define T550_LOOK_COPY      0x59504F43u                 /* "COPY" */
#define T550_LOOK_SHOW      0x574F4853u                 /* "SHOW" */
#define T550_LOOK_SKIP      0x50494B53u                 /* "SKIP" */

typedef struct _T550_LOOK_HEAD {
    unsigned int Kind, Bytes;                           /* Bytes: with this head, a multiple of 8 */
    unsigned int Part, Frame, Device, Number;           /* Number: of the drawing that the entry belongs to */
} T550_LOOK_HEAD;

typedef struct _T550_LOOK_PIC {
    unsigned int Id, Sub, Width, Height, Format, Bits, Count, Flags;    /* Id 0 = none; Flags: 1 = shared (Far), 2 = made by somebody else */
} T550_LOOK_PIC;

typedef struct _T550_LOOK_CODE {                        /* once for every program; the words follow */
    T550_LOOK_HEAD Head;
    unsigned int   Key, Pixel, Words, Chip;             /* Key: sum of the text; Chip: instructions */
} T550_LOOK_CODE;

#define T550_LOOK_CORNERS   48
#define T550_LOOK_TEX       8
typedef struct _T550_LOOK_DRAWING {                     /* floats for every corner and input follow */
    T550_LOOK_HEAD Head;
    unsigned int   Vs, Ps;                              /* Key of the programs */
    unsigned int   Prim, Count, Corners, Inputs;        /* Corners: so many are recorded (in the order of drawing), each with Inputs times four floats */
    int            Clip[4], Scissor[4];
    unsigned int   View[4];                             /* x, y, width, height */
    float          Depth[2];
    unsigned int   Blend, RenderControl, Srgb, Result;
    unsigned int   Samplers;                            /* pixel program: which textures it reads, one bit each */
    unsigned int   Input[8];                            /* use | its number << 8 | type << 16 */
    T550_LOOK_PIC  Target, Tex[T550_LOOK_TEX];
    unsigned int   Unit[T550_LOOK_TEX];
    unsigned int   State[T550_LOOK_TEX][8];             /* address u, v; filter large, small, levels; srgb, largest level, border colour */
    unsigned int   Bools[2];
    unsigned int   Rs[256];
    float          Vc[48][4], Pc[64][4];
} T550_LOOK_DRAWING;

#define T550_LOOK_BEFORE    100
#define T550_LOOK_AFTER     101
#define T550_LOOK_WHOLE     102                         /* the picture that is shown */
typedef struct _T550_LOOK_PIXELS {                      /* Across * Down pixels at even distances out of Rect; Unit bytes each, follow */
    T550_LOOK_HEAD Head;
    unsigned int   What;                                /* the number of a texture, or T550_LOOK_* */
    unsigned int   Id, Format, Unit, Across, Down;
    int            Rect[4];
} T550_LOOK_PIXELS;

typedef struct _T550_LOOK_MOVE {
    T550_LOOK_HEAD Head;
    unsigned int   What, Color, Flags, Result;          /* 1 copy with sizes, 2 copy of a texture, 3 fill, 4 depth buffer */
    T550_LOOK_PIC  From, To;
    int            FromRect[4], ToRect[4];
} T550_LOOK_MOVE;

typedef struct _T550_LOOK_SHOWN {
    T550_LOOK_HEAD Head;
    T550_LOOK_PIC  From;
    unsigned int   Flags, Result;
} T550_LOOK_SHOWN;

#endif
