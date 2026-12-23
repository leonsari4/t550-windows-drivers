/* adreno.h - the graphics chip (Adreno 306) as a copying machine for the full driver mode (adreno.c) */
#ifndef T550_ADRENO_H
#define T550_ADRENO_H

/* why the chip is not used (registry Live\GpuWhy) */
#define AD_OK        0
#define AD_MAP       1      /* registers or memory could not be mapped */
#define AD_BUSY      2      /* it is switched on already: somebody else uses it */
#define AD_CLOCK     3      /* the clock source did not follow */
#define AD_POWER     4      /* no power */
#define AD_CLOCKS    5      /* a clock did not start */
#define AD_REGS      6      /* it does not keep a test value */
#define AD_UCODE     7      /* the microcode did not read back right */
#define AD_SMMU      8      /* a clock of the memory unit did not start */
#define AD_INIT      9      /* the command processor did not start */
#define AD_SPEED     10     /* the 266 MHz clock could not be set */
#define AD_FILES     11     /* the microcode files are missing or wrong */
#define AD_TRIAL     12     /* the first copy was wrong */
#define AD_HANG      13     /* a later job did not end */
#define AD_DRAW      14     /* the first drawings were wrong (trial.c) */

/* why it does not run at 400 MHz (registry Live\FastWhy) */
#define AD_FAST_BUSY  1     /* a job was still running: asked again */
#define AD_FAST_CLOCK 2     /* the clock did not follow */
#define AD_FAST_WRONG 3     /* the small pictures after it were wrong, or did not end */

#define AD_BATCH     16     /* most copies per call of AdrenoCopy */

#define AD_WORDS     7000   /* most words per call of AdrenoRun */

typedef struct _AD_REGION {
    volatile UCHAR *Va;
    SIZE_T          Size;
} AD_REGION;

/* pictures of 4 bytes per pixel; Clip = the part of DstRect to draw; Turn = D3DKMDT_VPPR_*: 1 none, 2 90, 3 180, 4 270 degrees */
typedef struct _AD_COPY {
    ULONG Dst, DstPitch, DstW, DstH;
    ULONG Src, SrcPitch, SrcW, SrcH;
    RECT  DstRect, SrcRect, Clip;
    ULONG Turn;
} AD_COPY;

typedef struct _ADRENO {
    AD_REGION       Gcc, Bimc, Gpu, Smmu, Tbu;
    volatile ULONG *Mem;            /* ring, fence, shaders and corners */
    ULONG           Pa;
    ULONG           Wptr, Seq;
    volatile LONG   On;             /* the interrupt routine may read registers */
    KEVENT          Done;
    ULONG           Why, WhyValue;
    /* as it was before */
    ULONG           OldCmd, OldCfg, OldGdsc, OldVote, OldPll, OldClk[5];
    ULONG           Undo;
    BOOLEAN         LeftOn;         /* could not be stopped: its memory is never given back */
    /* for the report */
    ULONG           Version, Copies, Batches, Lists, LongestUs, Irqs, IrqErrors, Mask;
    ULONGLONG       SumUs;
    BOOLEAN         Fast;           /* 400 MHz */
    ULONG           FastWhy;        /* AD_FAST_*: why not */
} ADRENO;

/* PASSIVE_LEVEL, one caller at a time for all but AdrenoIsr */
BOOLEAN AdrenoStart(ADRENO *A, const ULONG *Pm4, const ULONG *Pfp);
VOID    AdrenoStop(ADRENO *A);
BOOLEAN AdrenoCan(const AD_COPY *C);
BOOLEAN AdrenoCopy(ADRENO *A, const AD_COPY *C, ULONG N);      /* FALSE = did not end: the chip is out of use then */
BOOLEAN AdrenoRun(ADRENO *A, const ULONG *Words, ULONG N);      /* a command list of draw.c, up to AD_WORDS words; the same */
BOOLEAN AdrenoFast(ADRENO *A, BOOLEAN Fast);    /* 400 or 266 MHz; FALSE = not done. 400 only with the voltage for it (t550plat) */
BOOLEAN AdrenoIsr(ADRENO *A);                                   /* TRUE = it was the chip; then AdrenoDpc has to follow */
VOID    AdrenoDpc(ADRENO *A);
ULONG   AdrenoCrc32(const UCHAR *Data, ULONG Len);

#define AD_PM4_BYTES 9220
#define AD_PM4_CRC   0xE68E4D55UL
#define AD_PFP_BYTES 1156
#define AD_PFP_CRC   0x0181387EUL

#endif
