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

/* the same for the depth and stencil test (tiles). If it is wrong only this test stays away, the GPU mode goes on without it */
#define DEPTH_STEPS 4                   /* loading and saving, depth, stencil after a reload, 16 bits */
#define DEPTH_BYTES 0x20000             /* memory for the pictures and constants */
typedef struct _DEPTH_RESULT {          /* also in the registry (GpuDepth) */
    ULONG Good;                         /* steps that were right */
    ULONG Hang;                         /* the next one did not end */
    ULONG Wrong, Place, Got, Want;      /* of the first step that was wrong: pixels, the first one: y << 16 | x, 1 << 31 = in the depth buffer */
} DEPTH_RESULT;

/* Lists: TILE_LIST_DRAW + 8 * DRAW_WORDS_MAX * 4 bytes; Own: from DrawOwn; Words: room for AD_WORDS */
BOOLEAN DepthTrial(volatile UCHAR *Mem, ULONG Pa, UCHAR *Lists, ULONG ListsPa, const DRAW_ITEM *Own, ULONG *Words, ULONG Room, TRIAL_RUN Run, PVOID Context, DEPTH_RESULT *Out);

#endif
