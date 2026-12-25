/*
 * t550gpu.h - what the Direct3D part (t550um.dll) and the graphics driver (t550disp.sys) tell each other
 *
 * The user-mode part never sends commands of the chip: it describes jobs.  The kernel part checks each one against
 * the size of the memory it names and builds the chip's commands itself, because the Adreno 306 is used without page
 * tables: a wrong address could reach any memory of the tablet.
 */
#ifndef T550GPU_H
#define T550GPU_H

/* private data of an allocation */
#define T550_ALLOC_MAGIC    0x35354C41u
#define T550_ALLOC_OWN      0           /* of the user-mode part; other kinds: D3DKMDT_STANDARDALLOCATION_TYPE */
#define T550_ALLOC_PRIMARY  1           /* what the panel shows: stored turned */

typedef struct _T550_ALLOC_INFO {
    unsigned int       Magic, Kind;
    unsigned int       Width, Height, Pitch, Format;        /* of the first picture in it */
    unsigned long long Bytes;
    /*
     * Of a picture that is shown: how it has to be turned for the panel (D3DDDI_ROTATION_*). The shared picture of
     * Windows itself is stored turned already (0); full screen programs draw upright and leave it to the driver.
     */
    unsigned int       Rotation;
    unsigned int       Shared;          /* programs hand it to each other: Windows allows that only without access for the processor */
} T550_ALLOC_INFO;

/*
 * Pictures start at a multiple of 256 bytes (the sides of a cube after the first one: 128). Lines: a multiple of 32 pixels (blocks), as the chip wants it, and
 * of 128 bytes. Unit = bytes per pixel or block. Of smaller levels the chip works the length out itself:
 */
#define T550_PITCH_UNIT(Unit)       ((Unit) * 32 < 128 ? 128u : (Unit) * 32u)
#define T550_PITCH(Bytes, Unit)     (((Bytes) + T550_PITCH_UNIT(Unit) - 1) & ~(T550_PITCH_UNIT(Unit) - 1))
#define T550_LEVEL_PITCH(P, L, U)   T550_PITCH((P) >> (L) ? (P) >> (L) : 1u, U)
#define T550_SURF(Offset)   (((Offset) + 255) & ~255u)

typedef struct _T550_BOX { int Left, Top, Right, Bottom; } T550_BOX;

/* a picture of 4 bytes per pixel inside an allocation */
typedef struct _T550_PIC {
    unsigned int Index;                 /* in the allocation list of the job */
    unsigned int Offset, Pitch, Width, Height;
} T550_PIC;

/* jobs, one after the other; Size = to the next one, a multiple of 8 */
#define T550_CMD_COPY       1
#define T550_CMD_FILL       2
#define T550_CMD_DATA       3           /* numbers for the drawing jobs after it: corners, indices, constants */
#define T550_CMD_CODE       4           /* a program of the chip (from sm2.c) for the drawing jobs after it */
#define T550_CMD_DRAW       5

typedef struct _T550_CMD {
    unsigned int Kind, Size;
} T550_CMD;

typedef struct _T550_CMD_COPY_DATA {    /* stretches if the rectangles differ; the pictures must not be the same */
    T550_CMD Head;
    T550_PIC Src, Dst;
    T550_BOX SrcRect, DstRect;
} T550_CMD_COPY_DATA;

typedef struct _T550_CMD_FILL_DATA {
    T550_CMD Head;
    T550_PIC Dst;
    T550_BOX Rect;
    unsigned int Color, Reserved[2];
} T550_CMD_FILL_DATA;

/*
 * Drawing. Everything that belongs to a drawing job comes with the buffer itself: the kernel part copies it before it
 * looks at it, so no program can change it afterwards. DATA and CODE jobs are numbered together, from 0, in every
 * buffer; a DRAW job names them by that number.
 */
#define T550_NO_ITEM        0xFFFFu
#define T550_TEXTURE_UNIT   256u        /* every level of a texture begins at a multiple of this */

typedef struct _T550_CMD_ITEM_DATA {    /* DATA and CODE; followed by Bytes bytes, filled up to a multiple of 8 */
    T550_CMD Head;
    unsigned int Bytes;
    unsigned int Pixel;                 /* CODE: a pixel program */
} T550_CMD_ITEM_DATA;

#define T550_STREAMS        16
#define T550_LINKS          12
#define T550_TEXTURES       16
#define T550_LEVELS         13
#define T550_CONSTS         512         /* groups of 4 numbers, both programs together */
#define T550_NO_REG         0xFFu       /* registers: 4 * number + component */

typedef struct _T550_STREAM {           /* one input of the vertex program */
    unsigned short Item, Stride;
    unsigned int   Offset;              /* of the first corner's value */
    unsigned char  Type;                /* D3DDECLTYPE */
    unsigned char  Reg;
    unsigned short Pad;
} T550_STREAM;

typedef struct _T550_LINK {             /* values that go from the corners to the pixels, in the pixel program's order */
    unsigned char Reg, Mask, Flat, Pad;
} T550_LINK;
#define T550_LINK_FLAT      1           /* Flat: the first corner's value for every pixel */
#define T550_LINK_SPRITE    2           /* for points: 0..1 across the point, 0, 1 */

typedef struct _T550_TEXTURE {
    unsigned int Unit, Index;           /* Index: in the allocation list */
    unsigned int Format, Width, Height, Pitch, Levels;
    unsigned int Cube;                  /* six sides, one after the other in every level */
    unsigned int Srgb;
    unsigned int Samp0, Samp1;          /* the chip's two sampler words */
    unsigned int Offset[T550_LEVELS];
    unsigned int Border;                /* the colour around it, as A8R8G8B8 */
    unsigned int Pad;
} T550_TEXTURE;

typedef struct _T550_TARGET {           /* another picture that the same job draws; as large as the first one */
    unsigned int Index, Format, Offset, Pitch;
    unsigned int Blend;                 /* like Blend of the job: which parts of it are written */
    unsigned int Reg;                   /* of its colour in the pixel program */
} T550_TARGET;
#define T550_TARGETS        4           /* most pictures of a job, with the first one */

/* Shape: how triangles are drawn, and the number of clip planes */
#define T550_SHAPE_LINES    1
#define T550_SHAPE_POINTS   2
#define T550_SHAPE_PLANES(n) ((n) << 4)
#define T550_PLANES         6

typedef struct _T550_CMD_DRAW_DATA {    /* followed by Textures times T550_TEXTURE, More times T550_TARGET, then 4 numbers for every clip plane */
    T550_CMD Head;
    unsigned int   Prim;                /* D3DPRIMITIVETYPE */
    unsigned int   Count;               /* corners or indices */
    unsigned int   Vertices;            /* how many corners the streams hold: every index is below it */
    unsigned int   IndexOffset;
    unsigned short IndexItem, IndexBytes;       /* 2 or 4 */
    unsigned short VsCode, PsCode, VsConst, PsConst;
    unsigned int   VsConsts, PsConsts;  /* groups of 4 numbers */
    /* the target */
    unsigned int   Index, Format, Offset, Pitch, Width, Height, Srgb;
    T550_BOX       Clip;
    T550_BOX       Solid;               /* a part of Clip where every pixel gets a new colour, whatever was there; empty = none is known */
    /* words of the chip without any address; the kernel part lets only harmless bits through */
    unsigned int   RenderControl, AlphaRef, SuMode, Blend, BlendControl, BlendColor[4], PolyOffset[2];
    unsigned int   PointSize;           /* in 1/16 pixel; with PointReg: the smallest one, and << 16 the largest */
    unsigned int   View[6];             /* x, y, z: offset and factor (floating point) */
    /*
     * The depth buffer, as large as the target or larger; ZFormat 0 = none. A job that neither tests nor writes it names
     * it too: then the kernel part can draw all jobs of a picture together. The last four are words of the chip.
     */
    unsigned int   ZIndex, ZFormat, ZOffset, ZPitch;
    unsigned int   DepthControl, StencilControl, StencilMask[2];        /* StencilMask: front and back */
    /* the programs */
    unsigned char  Position, PointReg, Color;
    unsigned char  More;                /* pictures after the first one */
    unsigned char  Streams, Links, Textures, Shape;
    T550_STREAM    Stream[T550_STREAMS];
    T550_LINK      Link[T550_LINKS];
} T550_CMD_DRAW_DATA;

#define T550_DEPTH_BYTES(F)         ((F) == 80 ? 2u : (F) == 75 || (F) == 77 ? 4u : 0u)      /* D16, D24S8, D24X8; 0 = no depth format */

typedef char T550_CMD_SIZES[(sizeof(T550_CMD_COPY_DATA) & 7) == 0 && (sizeof(T550_CMD_FILL_DATA) & 7) == 0 &&
                            (sizeof(T550_CMD_ITEM_DATA) & 7) == 0 && (sizeof(T550_CMD_DRAW_DATA) & 7) == 0 &&
                            (sizeof(T550_TEXTURE) & 7) == 0 && (sizeof(T550_TARGET) & 7) == 0 ? 1 : -1];

#define T550_CMDS_MAX       200         /* most jobs in one buffer */
#define T550_ITEMS_MAX      200

/* what the Direct3D part tells the driver about itself now and then, for the report (escape call) */
#define T550_STAT_MAGIC     0x35355453u
#define T550_STATS          6           /* programs that are remembered */

/* a program of Direct3D that could not be translated, as Windows gave it: for the report (escape call; registry GpuBadProgram) */
#define T550_BAD_MAGIC      0x44414235u
#define T550_BAD_WORDS      700
#define T550_BADS           2           /* the first one of Windows' desktop, the first one of any other program */
typedef struct _T550_BAD {
    unsigned int Magic, Error, Words;                   /* Error: SH_*; Words: its whole length */
    char         Name[20];
    unsigned int Token[T550_BAD_WORDS];
} T550_BAD;

/*
 * The long pixel programs of Windows' desktop, with the numbers and textures they were drawn with first: blur is one of
 * them, and to make it faster its text has to be known (escape call; registry GpuLongProgram; in the report)
 */
#define T550_LONG_MAGIC     0x4E4C3535u
#define T550_LONG_WORDS     1500
#define T550_LONGS          3
#define T550_LONG_FROM      200                         /* so many instructions of the chip make a program a long one */
#define T550_LONG_VS        300
typedef struct _T550_LONG {
    unsigned int Magic, Words, Chip, Key;               /* Words: of the text; Chip: instructions; Key: sum of the text */
    char         Name[20];
    unsigned int Target[6];                             /* width, height, format, blending; width and height of the part that is drawn */
    struct { unsigned int Width, Height, Format, Levels, Address, Filter, Linear; } Tex[4];
    unsigned int Const[32][4];                          /* floats */
    /* the drawing that all this belongs to: the how many-th one with this program, and four pixels of the target before and after it */
    unsigned int Draw, Before[4], After[4];
    struct { unsigned int Low, Mean, High, Color; } Seen[2];                    /* its first two textures: opacity 0..255, mean colour */
    unsigned int Inputs, VsWords;
    struct { unsigned int Kind, First[4], Last[4]; } In[8];     /* use | its number << 8 | type << 16; floats of the first and of the last corner */
    unsigned int VsConst[16][4], VsToken[T550_LONG_VS];
    unsigned int Token[T550_LONG_WORDS];
} T550_LONG;

/*
 * What the Direct3D part may offer: the kernel part's answer to its question at the start of a program (registry
 * T550Disp\\Level91 = 1: the service has seen Windows' desktop crash with level 9.3, or somebody has set it)
 */
#define T550_OFFER_MAGIC    0x4C355435u
typedef struct _T550_OFFER {
    unsigned int Magic, Level;                          /* 0x9100 or 0x9300, like D3D_FEATURE_LEVEL */
    unsigned int Plain;                                 /* registry NoQuick = 1: the desktop's programs are drawn as they are (t550um/fast.c) */
} T550_OFFER;

/* a kind of picture and what the driver has found out about it (t550disp/render.c, WantTiles); for the report (registry GpuKinds) */
#define T550_KINDS          64
typedef struct _T550_KIND {
    unsigned int Key, Used;                             /* Used: when it was last seen, 0 = free */
    unsigned int Seen, Known;                           /* pictures; of them timed */
    unsigned int Part;                                  /* the part of its areas that is really drawn, in 1/256 */
    unsigned int Us[2];                                 /* straight into memory, through the chip's own memory; 0 = not measured */
    unsigned int KPixels;                               /* 1024 pixels that its drawings may touch at most */
} T550_KIND;

/* the job that took the chip longest, for the report (registry GpuSlow) */
#define T550_SLOW_DRAWS     28
typedef struct _T550_SLOW {
    unsigned int Us, Draws, KPixels, Targets;           /* KPixels: 1024 pixels that the drawings may touch at most */
    struct {
        unsigned short W, H, ClipW, ClipH, TexW, TexH;
        unsigned short Count;                           /* corners */
        unsigned char  Textures, NewTarget;
        unsigned short VsUnits, PsUnits;                /* groups of 4 instructions */
        unsigned int   Blend;
    } Draw[T550_SLOW_DRAWS];
} T550_SLOW;

typedef struct _T550_STAT {
    unsigned int Magic;
    char         Name[20];              /* of the program */
    unsigned int Devices, Shows, Draws, Skipped;        /* Skipped: drawing calls without a picture */
    unsigned int Programs, BadPrograms, LastProgram;    /* LastProgram: SH_* of the last one that could not be translated */
    unsigned int SendErrors, LastError, Depth;          /* Depth: drawings with the depth test on */
    unsigned int Straight, Past, Waited, WaitedUs;      /* pictures out of ordinary memory: written into their surface, handed to the chip because it still used the surface, waited for */
} T550_STAT;

#endif
