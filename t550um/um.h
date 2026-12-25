/* um.h - data of the Direct3D part (t550um.dll) */
#ifndef T550_UM_H
#define T550_UM_H

#include "sm2.h"

/* every file has to see the same tables of Windows: they lie inside of UM_DEVICE */
C_ASSERT(D3D_UMD_INTERFACE_VERSION == D3D_UMD_INTERFACE_VERSION_WIN8);

typedef struct _UM_ADAPTER {
    HANDLE Runtime;
    UINT   Level;                       /* highest feature level that may be offered: 0x9100 or 0x9300 */
    BOOL   Old;                         /* Direct3D 9 itself asks (or an older one), not the level 9 layer of Direct3D 11 */
    BOOL   Plain;                       /* no programs written anew (fast.c) */
} UM_ADAPTER;

typedef struct _UM_SURFACE {            /* one picture: a mip level or a side of a cube */
    UINT   Width, Height, Depth, Rows, Pitch, Slice;    /* Rows: of blocks for compressed formats; Slice 0 = Pitch * Rows */
    UINT   Offset;                      /* inside the allocation */
    UCHAR *Mem;                         /* in ordinary memory instead */
} UM_SURFACE;

typedef struct _UM_RESOURCE {
    HANDLE        Runtime;
    UINT          Format, Flags, Bits, Block, Count;
    UINT          Levels;                      /* of a texture; Count / Levels = 6 for a cube */
    D3DKMT_HANDLE Alloc;                /* graphics memory; 0 = every surface has its Mem */
    UINT          Bytes;
    BOOL          Opened;               /* made by somebody else */
    UCHAR        *Own;                  /* memory of ours behind Mem */
    UINT          Locks;                /* how often it is locked now */
    UCHAR        *Map;                  /* where, while it is */
    BOOL          Far;                  /* the processor cannot reach it (shared): the chip copies it to Near and back */
    BOOL          Changed;              /* Near has to go back */
    BOOL          Auto;                 /* Direct3D 9 knows only the largest level, the others are made here (AUTOGENMIPMAP) */
    BOOL          Stale;                /* ... and have to be made before the texture is read */
    UCHAR        *Twin;                 /* the same bytes in ordinary memory, while only Upload writes to it (letters: small pieces with odd edges) */
    UCHAR         TwinState;            /* TWIN_* */
    struct _UM_RESOURCE *Near;
    UM_SURFACE    Surf[1];
} UM_RESOURCE;

#define TWIN_NONE   0                   /* nothing has been written yet */
#define TWIN_GOOD   1
#define TWIN_OFF    2                   /* something else has written to the surface, or it is not worth it */
#define TWIN_MOST   0x400000u           /* 4 MB */
#define TWIN_WHOLE  0x100000u           /* 1 MB, if the surface is written as a whole: perhaps it always is, like the pictures of a video */

typedef struct _UM_SHADER {             /* a translated program (sm2.h without the empty places) */
    BOOL               Pixel;
    int                Error;           /* SH_*: why it cannot be used */
    UINT               Words, Consts;
    UCHAR              Position, PointSize, Kills;
    UCHAR              Color[4];        /* one for each picture */
    UCHAR              Link[SH_LINKS], LinkMask[SH_LINKS], Key[SH_LINKS];
    UCHAR              Faces;
    UINT               Ints;
    UINT               Samplers;
    UCHAR              SamplerKind[16];
    UINT               Inputs;
    struct { UCHAR Usage, Index, Reg, Number; } Input[16];
    struct { USHORT From; UINT Num[4]; } *Const;
    unsigned long long *Code;
    SH_PLACE           Place;           /* vertex program: how the processor works out the position */
    UINT              *Tokens;          /* the program as it came, for that and for its variants */
    UINT               Bytes, Model;    /* of Tokens; shader model 1, 2, 3 */
    BOOL               Own;             /* reads constants that this driver fills in (SH_OWN_CONSTS) */
    SH_STATE           State;           /* what it was translated for */
    struct _UM_SHADER *Next;            /* the same for another state */
    UINT               Route;           /* made by Direct: which coordinates go to which texture */
    UINT               Drawn;           /* a long one: how often (T550_LONG) */
    /* a long one of the desktop in two parts (fast.c): Part is drawn into a picture as large as texture Unit, Rest reads that one instead of it */
    struct _UM_SHADER *Part, *Rest;
    UINT               Unit;
    /* where it is in the buffer that is being filled, if Buffer says so */
    UINT               Buffer, Item, ConstBuffer, ConstItem, ConstSerial;
} UM_SHADER;

typedef struct _UM_DECL {               /* where the corners' values are */
    UM_SHADER         *Direct;          /* programs for corners that lie on the screen already (POSITIONT), one for each Route */
    UINT               Count;
    D3DDDIVERTEXELEMENT E[1];
} UM_DECL;

typedef struct _UM_STREAM {
    UM_RESOURCE *Buffer;
    const UCHAR *User;                  /* the program's own memory instead */
    UINT         Offset, Stride;
} UM_STREAM;

/* memory where new pictures wait while the chip still uses the surface that they are for (um.c, Upload) */
#define UM_SMALLS       4               /* pictures for the first parts of programs, of different sizes: taskbar, Start, Action Center... */

#define UM_UPLOADS      8               /* one for each buffer on its way: Windows draws two or three pictures ahead */
#define UM_UPLOAD_LEAST 0x40000u        /* 256 KB */
#define UM_UPLOAD_MOST  0x1000000u      /* 16 MB: nothing larger goes this way */
#define UM_UPLOAD_KEEP  600             /* given back after so many buffers without use, some seconds */

typedef struct _UM_UPLOAD {
    UM_RESOURCE *R;                     /* mapped while it is being filled, until the buffer that uses it is sent */
    UINT         Used;                  /* bytes from the start that are taken */
    UINT         Last;                  /* the buffer that used it last */
} UM_UPLOAD;

typedef struct _UM_DEVICE {
    HANDLE                    Runtime, Context;
    BOOL                      Old;              /* as in UM_ADAPTER */
    D3DDDI_DEVICECALLBACKS    Cb;
    /* the buffer being filled */
    UCHAR                    *Cmd;
    UINT                      CmdSize, CmdUsed, Cmds, Items;
    UINT                      Buffer;           /* its number, never 0 */
    D3DDDI_ALLOCATIONLIST    *List;
    UINT                      ListSize, ListUsed;
    D3DDDI_PATCHLOCATIONLIST *Patch;
    UINT                      PatchSize;
    /* state */
    UM_RESOURCE              *Target;
    UM_RESOURCE              *Depth;            /* depth buffer, NULL = none */
    UINT                      TargetSub;
    UM_RESOURCE              *Other[T550_TARGETS - 1];         /* further pictures that are drawn at the same time */
    UINT                      OtherSub[T550_TARGETS - 1];
    D3DDDIARG_VIEWPORTINFO    View;
    FLOAT                     MinZ, MaxZ;
    BOOL                      Wide;             /* a perspective projection: fog goes by the distance (w) */
    FLOAT                     Plane[T550_PLANES][4];
    RECT                      Scissor;
    UINT                      Rs[256];          /* D3DDDIRS_* */
    UINT                      Tss[16][36];      /* D3DDDITSS_* */
    UM_RESOURCE              *Tex[16];
    UM_SHADER                *Vs, *Ps;
    UM_DECL                  *Decl;
    UM_STREAM                 Stream[16];
    UM_RESOURCE              *Index;
    const UCHAR              *IndexUser;
    UINT                      IndexBytes;
    FLOAT                     Vc[256][4], Pc[256][4];
    BOOL                      Vb[16], Pb[16];           /* on/off constants */
    INT                       Vi[16][4], Pi[16][4];     /* whole-number constants */
    BOOL                      Back;                     /* the back sides of the triangles are being drawn */
    FLOAT                     Dc[2][4];                 /* constants of the programs made by Direct */
    UINT                      DcSerial;
    UINT                      VcSerial, PcSerial;       /* count up with every change */
    UINT                      Freq[16];                 /* of each stream: D3DSTREAMSOURCE_* */
    UINT                      Instance;                 /* the copy that is being drawn */
    UINT                      Order[2048];      /* room for Draw */
    /* of our own: for copies with another size or format, filling, texture levels; made when first needed */
    UM_SHADER                *QuadVs, *QuadCopy, *QuadFill;
    T550_STAT                 Stat;
    HANDLE                    Adapter;
#ifdef UM_TRACE
    BOOL                      NoPlace;                  /* test: draw without Tighten */
#endif
    UM_RESOURCE              *Empty[2];         /* flat and cube: where a program reads and no texture is set */
    UM_RESOURCE              *Small[UM_SMALLS]; /* see UM_SHADER.Part */
    UINT                      SmallNow;
    BOOL                      Desk, Plain;      /* this is Windows' desktop; no programs written anew */
    UM_UPLOAD                 Up[UM_UPLOADS];
    UINT                      UpNow;            /* the one that is being filled */
} UM_DEVICE;

/* um.c */
PVOID   UmZero(SIZE_T Bytes);
VOID    UmDrop(PVOID P);
HRESULT UmSend(UM_DEVICE *D);
BOOL    UmRoom(UM_DEVICE *D, UINT Bytes, UINT Jobs, UINT Items, UINT Allocations);     /* sends if there is no room for all of it */
PVOID   UmJob(UM_DEVICE *D, UINT Kind, UINT Bytes);
UINT    UmListed(UM_DEVICE *D, const UM_RESOURCE *R, BOOL Write);
VOID    UmTell(UM_DEVICE *D);           /* numbers for the report */
VOID    UmTellBad(UM_DEVICE *D, const UINT *Code, UINT Words, UINT Error);     /* a program that could not be translated */
HRESULT UmLevels(UM_DEVICE *D, UM_RESOURCE *R);        /* makes the smaller levels of a texture */
VOID    UmEscape(UM_DEVICE *D, PVOID Data, UINT Bytes);  /* something for the report, to the kernel part */
typedef VOID UM_SEE(PVOID Context, const UCHAR *Bits, const UM_SURFACE *S);
BOOL    UmPeek(UM_DEVICE *D, UM_RESOURCE *R, UINT Sub, UM_SEE *See, PVOID Context);    /* a look at a picture as the chip leaves it: waits for all the work before */
UM_RESOURCE *UmEmpty(UM_DEVICE *D, BOOL Cube);
UM_RESOURCE *UmSmall(UM_DEVICE *D, UINT Width, UINT Height);    /* a picture of our own that the chip draws and reads; NULL = no memory */
HRESULT UmSlow(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From);     /* like UmQuad, by the processor */
#ifdef UM_TRACE
VOID    UmTrace(PCSTR Format, ...);
#define Trace UmTrace
#else
#define Trace(...) ((void)0)
#endif

/* um3d.c */
VOID    UmDrawInit(UM_DEVICE *D);
VOID    UmDrawFuncs(D3DDDI_DEVICEFUNCS *F);
VOID    UmDrawEnd(UM_DEVICE *D);
VOID    UmForget(UM_DEVICE *D, const VOID *Thing);      /* a resource or program that goes away */
HRESULT UmQuad(UM_DEVICE *D, UM_RESOURCE *T, UINT Ts, const RECT *To, UM_RESOURCE *S, UINT Ss, const RECT *From, BOOL Smooth, const UINT *Color);
HRESULT UmClear(UM_DEVICE *D, const RECT *To, UINT Flags, UINT Color, FLOAT Z, UINT Stencil);      /* D3DCLEAR_*, with the depth buffer that is set */

#endif
