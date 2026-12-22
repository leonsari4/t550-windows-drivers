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

#endif
