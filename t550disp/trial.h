/* trial.h - small drawings before Windows may use the chip for drawing (trial.c) */
#ifndef T550_TRIAL_H
#define T550_TRIAL_H

#define TRIAL_COUNT 8
#define TRIAL_BYTES 0x1A000             /* memory that the chip reads and writes for it */
#define TRIAL_EDGE  6                   /* pixels that may differ: at an edge the chip may decide differently */

typedef struct _TRIAL_RESULT {          /* also in the registry (GpuTrial): the app reads it */
    ULONG Count, Done, Bad, Hang;       /* Done, Bad: bit per drawing; Hang: number of the one that did not end, + 1 */
    struct {
        USHORT Wrong, Most;             /* wrong pixels, largest difference */
        ULONG  Place, Got, Want;        /* the first wrong one: y << 16 | x */
    } Test[TRIAL_COUNT];
} TRIAL_RESULT;

typedef BOOLEAN (*TRIAL_RUN)(PVOID Context, const ULONG *Words, ULONG N);     /* FALSE = did not end */

/* TRUE = every picture is right. Mem, Pa: TRIAL_BYTES bytes; Words: room for DRAW_BEGIN_MAX + DRAW_WORDS_MAX */
BOOLEAN DrawTrial(volatile UCHAR *Mem, ULONG Pa, ULONG *Words, TRIAL_RUN Run, PVOID Context, TRIAL_RESULT *Out);

/*
 * The same for drawing through the chip's own small memory (tiles): transparent layers, then the depth and stencil test.
 * What is wrong stays away, the GPU mode goes on without it.
 */
#define DEPTH_LAYERS 1                  /* the first step alone is enough for pictures without a depth buffer */
#define DEPTH_STEPS 5                   /* layers, loading and saving, depth, stencil after a reload, 16 bits */
#define DEPTH_BYTES 0x20000             /* memory for the pictures and constants */
typedef struct _DEPTH_RESULT {          /* also in the registry (GpuDepth) */
    ULONG Good;                         /* steps that were right */
    ULONG Hang;                         /* the next one did not end */
    ULONG Wrong, Place, Got, Want;      /* of the first step that was wrong: pixels, the first one: y << 16 | x, 1 << 31 = in the depth buffer */
    ULONG Changed;                      /* pixels that the layers have changed; 0 = they were not drawn at all */
} DEPTH_RESULT;

/* the same for what feature level 9.3 brings: one colour into pictures of other formats, into two pictures at once, and the colour around a texture */
#define FORMAT_STEPS 6                  /* 4 * 16 bits, one, two, four floating point numbers, two pictures, border */
typedef struct _FORMAT_RESULT {         /* also in the registry (GpuFormats) */
    ULONG Done, Good, Hang;             /* Done, Good: bit per step; Hang: number of the one that did not end, + 1 */
    ULONG Got[FORMAT_STEPS][4];         /* the pixel in the middle */
} FORMAT_RESULT;

#ifdef T550_DRAW_H                     /* not for the app, which only reads the results */
/* FALSE = the chip hangs. The memory as for DepthTrial */
BOOLEAN FormatTrial(volatile UCHAR *Mem, ULONG Pa, const DRAW_ITEM *Own, ULONG *Words, TRIAL_RUN Run, PVOID Context, FORMAT_RESULT *Out);
/* Lists: TILE_LIST_DRAW + 40 * DRAW_WORDS_MAX * 4 bytes; Own: from DrawOwn; Words: room for AD_WORDS */
BOOLEAN DepthTrial(volatile UCHAR *Mem, ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, DEPTH_RESULT *Out);

#endif

/*
 * What drawing costs on this chip right now: the same layers straight into memory and through the small memory. The driver
 * chooses the way by these numbers. Pictures of BENCH_K * 1024 pixels.
 */
#define BENCH_W     256
#define BENCH_H     96
#define BENCH_K     (BENCH_W * BENCH_H / 1024)
#define BENCH_BYTES 0x40000             /* memory: target and texture */
typedef struct _DRAW_COST {             /* also in the registry (Cost*) */
    ULONG Opaque, Blend;                /* straight into memory: ns per 1024 pixels of a layer without / with transparency */
    ULONG Layer, Tile;                  /* through the small memory: ns per 1024 pixels of a layer; ns per tile for loading and saving */
    ULONG Job;                          /* ns per drawing job, whatever its size */
    ULONG Load;                         /* the part of Tile that a tile without loading saves */
    ULONG Measured;                     /* how often; 0 = only a guess */
} DRAW_COST;
typedef ULONGLONG (*BENCH_CLOCK)(VOID); /* microseconds */

#ifdef T550_DRAW_H
/* FALSE = the chip hangs or the numbers make no sense: Cost stays as it is */
BOOLEAN DrawBench(ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, BENCH_CLOCK Clock, DRAW_COST *Cost);

#endif

#endif
