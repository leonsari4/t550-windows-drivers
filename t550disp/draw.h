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

/* commands for the chip; they return the number of words. Target, Tex: physical address of the allocations */
ULONG DrawBegin(ULONG *Out);
ULONG DrawSync(ULONG *Out);             /* what was drawn so far can be read as a texture after it */
ULONG DrawWords(ULONG *Out, const T550_CMD_DRAW_DATA *D, const DRAW_ITEM *Items, ULONG Target, const ULONG *Tex);

#endif
