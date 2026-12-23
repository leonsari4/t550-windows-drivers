/* draw.h - drawing jobs of the Direct3D part: check and command list for the Adreno 306 (draw.c) */
#ifndef T550_DRAW_H
#define T550_DRAW_H
#include "../common/t550gpu.h"

typedef struct _DRAW_CODE {             /* what a program of the chip uses, found out by reading it */
    ULONG   Units;                      /* length in groups of 4 instructions */
    ULONG   Regs, Half;                 /* registers of 4 numbers */
    ULONG   Consts;                     /* groups of 4 numbers */
    ULONG   Samplers;                   /* bit per texture unit */
    ULONG   Values;                     /* numbers that it reads per corner */
    BOOLEAN Pixel, Indexed, Kills;
} DRAW_CODE;

typedef struct _DRAW_ITEM {             /* a DATA or CODE job */
    const UCHAR *Data;
    ULONG        Bytes, Pa;             /* Pa: where the chip finds it; set when the job runs */
    BOOLEAN      IsCode;
    DRAW_CODE    Code;
} DRAW_ITEM;

#define DRAW_BEGIN_MAX  120             /* words of DrawBegin, DrawSync, DrawWords */
#define DRAW_SYNC_MAX   10
#define DRAW_WORDS_MAX  800

/* TRUE: only instructions that calculate, read textures and end; nothing that names an address or jumps */
BOOLEAN DrawReadCode(const ULONGLONG *Code, ULONG Bytes, BOOLEAN Pixel, DRAW_CODE *C);

/* everything but the size of the allocations; Bytes = of the job with its textures */
BOOLEAN DrawCheck(const T550_CMD_DRAW_DATA *D, ULONG Bytes, const DRAW_ITEM *Items, ULONG Count);

/* first byte after the picture, from the start of its allocation; 0 = impossible numbers */
ULONGLONG DrawTargetEnd(const T550_CMD_DRAW_DATA *D);
ULONGLONG DrawTextureEnd(const T550_TEXTURE *T);
ULONGLONG DrawDepthEnd(const T550_CMD_DRAW_DATA *D);    /* of the depth buffer */

/* commands for the chip; they return the number of words. Target, Tex: physical address of the allocations */
ULONG DrawBegin(ULONG *Out);
ULONG DrawSync(ULONG *Out);             /* what was drawn so far can be read as a texture after it */
ULONG DrawWords(ULONG *Out, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, ULONG Target, const ULONG *Tex);

/*
 * Depth and stencil tests: the chip can do them only in its own small memory (128 KB). The picture is cut into tiles that
 * fit in there together with their part of the depth buffer. For every tile the chip runs four lists: load the picture,
 * load the depth buffer, draw all the jobs, save both. The lists are the same for every tile and lie in memory (Pa).
 */
#define TILE_OWN        6               /* programs and corners of the driver itself */
#define TILE_OWN_BYTES  0x1000
#define TILE_LISTS      4
#define TILE_HEAD_MAX   60              /* words: DrawTilesHead, DrawTilesLoad, DrawTilesSave, DrawTilesBegin, DrawTilesOne */
#define TILE_LOAD_MAX   500
#define TILE_SAVE_MAX   400
#define TILE_BEGIN_MAX  10
#define TILE_ONE_MAX    40

typedef struct _DRAW_TILES {
    const DRAW_ITEM *Own;
    ULONG            Format, Srgb, Width, Height, Pitch, Pa;    /* the target */
    ULONG            ZFormat, ZPitch, ZPa;                      /* the depth buffer */
    ULONG            BinW, BinH, ZBase;                         /* size of a tile, place of its depth in the small memory */
    T550_BOX         Box;                                       /* what the jobs so far can change */
    BOOLEAN          Color;                                     /* some job writes the picture; else only the depth buffer is loaded and saved */
} DRAW_TILES;

BOOLEAN DrawOwn(volatile UCHAR *Mem, ULONG Pa, DRAW_ITEM *Own);         /* once: TILE_OWN_BYTES bytes, TILE_OWN items */
BOOLEAN DrawDepth(const T550_CMD_DRAW_DATA *D);                         /* does the job test or write the depth buffer? */
BOOLEAN DrawTilesFor(DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, ULONG Target, ULONG Depth, const DRAW_ITEM *Own);
BOOLEAN DrawTilesSame(const DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, ULONG Target, ULONG Depth);     /* can this job join in? */
ULONG   DrawTilesHead(ULONG *Out, const DRAW_TILES *T);                 /* the drawing list: its start, then every job */
ULONG   DrawTilesJob(ULONG *Out, DRAW_TILES *T, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, const ULONG *Tex);
ULONG   DrawTilesLoad(ULONG *Out, const DRAW_TILES *T, BOOLEAN Depth);
ULONG   DrawTilesSave(ULONG *Out, const DRAW_TILES *T);
ULONG   DrawTilesBegin(ULONG *Out, const DRAW_TILES *T);                /* for the ring, after DrawBegin */
ULONG   DrawTilesOne(ULONG *Out, const DRAW_TILES *T, ULONG N, const ULONG *Pa, const ULONG *Words);    /* tile N; 0 = no more */

/* where the lists lie in their piece of memory; the drawing list is the last one and takes the rest */
#define TILE_LIST_COLOR 0x0000
#define TILE_LIST_DEPTH 0x1000
#define TILE_LIST_SAVE  0x2000
#define TILE_LIST_DRAW  0x3000
VOID    DrawTilesLists(UCHAR *Mem, ULONG Pa, const DRAW_TILES *T, ULONG Drawing, ULONG *ListPa, ULONG *ListWords);  /* all but the drawing list */
ULONG   DrawTilesRing(ULONG *Out, ULONG Room, const DRAW_TILES *T, ULONG *Tile, const ULONG *ListPa, const ULONG *ListWords);   /* a list for the ring with as many tiles as fit; 0 = all are done */
VOID    DrawOwnJob(T550_CMD_DRAW_DATA *D, ULONG Width, ULONG Height, ULONG Fmt, ULONG Ps, ULONG Corners, ULONG Count, const DRAW_ITEM *Own);  /* our own programs over a whole picture */

#endif
