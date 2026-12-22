/* flip.h - tear-free pictures: two picture buffers that the display unit swaps between two refreshes (flip.c) */
#ifndef T550_FLIP_H
#define T550_FLIP_H

/* why pictures are not swapped (registry Live\FlipWhy, shown by the app) */
#define FLIP_OK         0
#define FLIP_SCREEN     1   /* not the T550's screen as the firmware sets it up */
#define FLIP_MEMORY     2   /* the memory behind the picture belongs to Windows */
#define FLIP_MAP        3   /* registers or memory could not be mapped */
#define FLIP_CLOCKS     4   /* the display unit's clocks are off: its registers must not be touched */
#define FLIP_REGS       5   /* the display unit is set up differently than expected */
#define FLIP_TRIAL      6   /* the first swaps were not taken over, or at a strange pace */
#define FLIP_TIMEOUT    7   /* a later swap was not taken over: back to one buffer */
#define FLIP_USER       8   /* switched off in the registry (NoFlip) */

#define FLIP_NREG       12

typedef struct _FLIP {
    volatile UCHAR *Mdp;            /* display unit registers from 0x1A01000 on */
    UCHAR          *Buf[2];         /* [0] = the firmware's picture memory, mapped by the caller */
    ULONG           Pa[2];
    SIZE_T          Size;
    PEX_TIMER       Timer;
    ULONG           Front;          /* the buffer that is shown, or will be from the next refresh on */
    BOOLEAN         On;
    ULONG           Why;
    ULONG           Reg[FLIP_NREG]; /* what the checks saw */
    ULONG           RefreshUs;      /* measured time of one refresh */
    ULONG           Flips;
    ULONG           LongestWaitUs;
    ULONGLONG       WaitUs;
} FLIP;

VOID    FlipStart(FLIP *F, UCHAR *Fb, ULONGLONG Pa, ULONG Width, ULONG Height, ULONG Pitch);
VOID    FlipStop(FLIP *F);          /* shows buffer 0 again and lets go of everything */
BOOLEAN FlipWait(FLIP *F);          /* until the last swap has happened: only then the other buffer may be written */
VOID    FlipShow(FLIP *F);          /* shows the other buffer from the next refresh on */

#endif
