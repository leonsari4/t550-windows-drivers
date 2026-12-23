/*
 * plat.h - T550 platform driver: CPU frequency/voltage scaling by load,
 * thermal limits, RPM (resource power manager) votes.
 *
 * All values below come from the stock SM-T550 kernel (LineageOS
 * android_kernel_samsung_msm8916, cm-14.1) and its device tree:
 *   clock-a53-8916   qcom,speed0-bin-v0, safe-freq 400 MHz
 *   cpr-regulator    fuse corners, ceilings/floors, CONFIG_APC_CPR_QUOT_BOOST
 *   mem-acc          corner-acc-map
 *   spm-regulator    PM8916 S2 (ULT HF buck, SID 1, base 0x1700)
 *   msm-thermal      limits 80/85/105 degC
 */
#ifndef PLAT_H
#define PLAT_H

#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"
#include "usbport.h"

/* ------------------------------------------------------------------ */
/* frequency table: stock speed0-bin-v0, then the overclock speeds of the  */
/* stock A53 PLL table (apcs_pll_freq: 1248, 1363.2, 1401.6 MHz) + 1305.6   */
/* ------------------------------------------------------------------ */
#define NFREQ           11

typedef struct _FREQ_ENTRY {
    ULONG Khz;
    ULONG Corner;      /* virtual corner 1..7 (information only) */
    ULONG Fuse;        /* fuse corner 1 SVS, 2 NOM, 3 TURBO (stock corner map 1 1 2 2 3 3 3) */
    ULONG Src;         /* APCS mux source: 4 = GPLL0 (800 MHz), 5 = A53 PLL */
    ULONG DivField;    /* APCS mux divider field = 2*div - 1 */
    ULONG PllL;        /* A53 PLL L value (19.2 MHz * L), 0 if GPLL0 */
} FREQ_ENTRY;

#define FUSE_SVS        1
#define FUSE_NOM        2
#define FUSE_TURBO      3

#define IDX_400         1   /* safe frequency */
#define IDX_533         2
#define IDX_800         3
#define IDX_998         4
#define IDX_1094        5
#define IDX_STOCK_TOP   6   /* 1190.4 MHz: Samsung's "1.2 GHz" */
#define IDX_OC_FIRST    7   /* 1248 MHz and up: overclock, only when switched on in t550info */
#define IDX_TOP         (NFREQ - 1)

extern const FREQ_ENTRY g_Freq[NFREQ];

/* ------------------------------------------------------------------ */
/* RPM / SMD                                                          */
/* ------------------------------------------------------------------ */
typedef struct _RPM {
    BOOLEAN    Ready;
    BOOLEAN    Broken;          /* a request failed: no more RPM use */
    T550_MMIO  Smem;            /* 0x86300000, 1 MiB; IPC doorbell is PLAT.Apcs + 8 */
    T550_MMIO  MsgRam;          /* 0x00060000, 32 KiB: RPM message RAM (SMEM aux region) */
    PT550_MMIO InfoRgn;         /* &Smem or &MsgRam: where the port info is */
    PT550_MMIO FifoRgn;         /* &Smem or &MsgRam: where the FIFOs are */
    ULONG      InfoExt;         /* aux base of the info / FIFO items (0 = SMEM) */
    ULONG      FifoExt;
    ULONG      InfoOff;         /* port info (2 x 11 words), offset in InfoRgn */
    ULONG      TxOff;           /* TX FIFO, offset in FifoRgn */
    ULONG      RxOff;           /* RX FIFO, offset in FifoRgn */
    ULONG      FifoSize;        /* per direction */
    ULONG      Cid;
    ULONG      MsgId;
    ULONG      Requests;
    ULONG      Acks;
    ULONG      Errors;
    ULONG      LastAckUs;
    ULONG      SblVersion;
    ULONG      RemoteState;
    ULONG      Stale;           /* stale bytes found at open */
    CHAR       LastError[96];
} RPM, *PRPM;

/* RPM resource types and keys (little-endian ASCII) */
#define RPM_TYPE_SMPA   0x61706D73  /* "smpa" */
#define RPM_TYPE_LDOA   0x616F646C  /* "ldoa" */
/* clocks: Linux include/linux/soc/qcom/smd-rpm.h, icc-rpm-clocks.c */
#define RPM_TYPE_MISC_CLK 0x306B6C63 /* "clk0" */
#define RPM_TYPE_BUS_CLK 0x316B6C63 /* "clk1": 0 = PCNoC, 1 = SNoC */
#define RPM_TYPE_MEM_CLK 0x326B6C63 /* "clk2": 0 = BIMC (memory) */
#define RPM_KEY_KHZ     0x007A484B  /* "KHz" */
#define RPM_KEY_ENABLE  0x62616E45  /* "Enab" */
#define RPM_SCALING_ID  2
#define RPM_KEY_SWEN    0x6E657773  /* "swen" */
#define RPM_KEY_UV      0x00007675  /* "uv"   */
#define RPM_KEY_CORN    0x6E726F63  /* "corn" */
#define RPM_KEY_MA      0x0000616D  /* "ma": load in mA; the RPM picks low or high power mode from it */

/* corner values as sent to the RPM (rpm-smd-regulator: level - 1) */
#define RPM_CORNER_SVS_SOC      3
#define RPM_CORNER_NORMAL       4
#define RPM_CORNER_TURBO        5
#define RPM_CORNER_SUPER_TURBO  6

typedef struct _RPM_KVP {
    ULONG Key;
    ULONG Value;
} RPM_KVP;

/* ------------------------------------------------------------------ */
/* temperature (TSENS v0.1)                                           */
/* ------------------------------------------------------------------ */
#define TSENS_N         5

typedef struct _TSENS {
    BOOLEAN   Present;          /* hardware enabled by the boot firmware */
    T550_MMIO Srot;             /* 0x004A8000 */
    T550_MMIO Tm;               /* 0x004A9000 */
    ULONG     Mode;
    ULONG     CalWord[3];       /* QFPROM 0x5C0D0, 0x5C0D4, 0x5C0EC */
    LONG      Slope[TSENS_N];
    LONG      Offset[TSENS_N];
    LONG      DegC[TSENS_N];    /* last reading */
    BOOLEAN   Valid[TSENS_N];
    ULONG     Code[TSENS_N];
} TSENS, *PTSENS;

extern const ULONG g_TsensHwId[TSENS_N];

/* ------------------------------------------------------------------ */
/* voltage rails                                                      */
/* ------------------------------------------------------------------ */
#define APC_MIN_UV      1050000     /* stock S2 regulator-min-microvolt */
#define APC_MAX_UV      1350000     /* stock S2 regulator-max-microvolt */
#define APC_OC_MIN_UV   1250000     /* overclock voltage setting: lowest value */
#define APC_OC_MAX_UV   1400000     /* overclock voltage setting: hard upper limit (owner's choice) */
#define OC_DEFAULT_UV   1350000
#define OC_START_DELAY_US   30000000ULL     /* overclock only 30 s after the driver starts */
#define OC_HOT_C        70      /* overclock speeds off from this CPU temperature ... */
#define OC_COOL_C       62      /* ... and on again below this one */

/* governor profiles, chosen from the mode and the Windows power settings */
#define PROF_SAVER      0       /* battery saver: at most 800 MHz */
#define PROF_BATTERY    1       /* "better battery" / power saver plan */
#define PROF_BALANCED   2       /* slider "better performance" (the default) = balanced */
#define PROF_PERF       3       /* game mode, mixed reality, legacy high performance slider */
#define PROF_MAXPERF    4       /* "best performance" / high performance plan */
#define NPROF           5

/* Windows EFFECTIVE_POWER_MODE values (powersetting.h), sent by the T550 service */
#define WINMODE_UNKNOWN         (-1)
#define WINMODE_BATTERY_SAVER   0
#define WINMODE_BETTER_BATTERY  1
#define WINMODE_BALANCED        2
#define WINMODE_HIGH_PERF       3
#define WINMODE_MAX_PERF        4
#define WINMODE_GAME            5
#define WINMODE_MIXED_REALITY   6

/* USB port trace (what the port does while a device is plugged in) */
#define USB_TRACE_N     36

typedef struct _USB_TRACE_ENTRY {
    ULONG Us;           /* time since the device was seen */
    ULONG Portsc;
    ULONG Cmd;
    ULONG Sts;
} USB_TRACE_ENTRY;

/* what the PHY said when a high-speed link was lost (or held) */
#define USB_TRY_N       6

typedef struct _USB_TRY {
    ULONG AtMs;         /* since the driver log started */
    ULONG HeldMs;
    ULONG Portsc;
    CHAR  Set;          /* PHY setting, -1 = unknown */
    BOOLEAN Ok;
    USHORT Int;         /* ULPI 0x13: VBUS and session state now; 0xFFFF = no answer */
    USHORT Latch;       /* ULPI 0x14: what happened since the plug-in (bit 0 = host disconnect) */
    USHORT Line;        /* ULPI 0x15 */
} USB_TRY;

/* ------------------------------------------------------------------ */
/* device context                                                     */
/* ------------------------------------------------------------------ */
/* result of the GPU test (gpu.c) */
#define GPU_BIG_RUNS 5              /* full-size runs: at each speed, then 400 MHz with memory stage A and B */
#define GPU_BIGS 2                  /* full-size drawings: fill, copy */
#define GPU_SPEEDS 3                /* GPU speeds tried by the test (gpu.c s_Speed) */
typedef struct _GPU_TEST {
    ULONG       Runs, Step;
    const CHAR *Error;
    ULONG       ErrorValue;
    BOOLEAN     HaveId, WriteOk;
    ULONG       BootCmd, BootCfg, BootGdsc, EndGdsc;
    ULONG       Version, Release, Config, Status, IntStatus, Back1, Back2;
    /* part 2: microcode and commands */
    BOOLEAN     Part2, UcodeOk, InitOk, RunOk, LeftOn;
    ULONG       BadPm4, BadPfp, BadIndex, BadValue;
    ULONG       Scratch, MemWrite, Fence, Guard;
    ULONG       InitUs, RunUs;
    /* part 3: where the time goes (0 start, 1 run, 2 second run) */
    ULONG       WptrDelay, IdleRptrUs[5], IdleBusyUs[5], IdleNohcUs[5], IdleBits[5], Run2Us, Scratch2, Run3Us;
    ULONG       TraceN[5], TraceUs[5][8], TraceSt[5][8];      /* RBBM_STATUS changes while waiting */
    ULONG       Waits;                                     /* bit per wait that ran */
    BOOLEAN     Run2Ok, Run3Ok;
    /* part 4: first drawing, in variants (gpu_draw.h DRAW_VARIANTS <= 8) */
    BOOLEAN     DrawTried, DrawOk;
    ULONG       DrawVariants, DrawGood, DrawSquare;            /* bits: variant drew the red square / any square */
    ULONG       DrawUs[8], DrawPixels[8], DrawFirst[8], DrawOther[8], DrawMinX[8], DrawMinY[8], DrawMaxX[8], DrawMaxY[8];
    ULONG       DrawCtr[8][20];
    ULONG       DrawFence, DrawStray, DrawStrayAt, DrawStrayVal, DrawPa, DrawRegs[8];
    ULONG       DrawDiff[8], DrawBadAt[8], DrawBadGot[8], DrawBadWant[8];  /* against the expected picture */
    ULONG       BigPa[2], BigCpuUs[GPU_BIG_RUNS], BigGood, BigStray, BigBadAt, BigBadGot, BigBadWant, BigRan[GPU_BIG_RUNS];
    ULONG       BigUs[GPU_BIG_RUNS][GPU_BIGS], BigBad[GPU_BIG_RUNS][GPU_BIGS];
    BOOLEAN     ScreenTried, ScreenDone;                        /* part 6d: on the real screen */
    ULONG       ScreenFrames, ScreenSumUs, ScreenMaxUs, ScreenLate, ScreenUnsaved, ScreenDiff;
    BOOLEAN     MemTried;                                       /* part 6c: memory clock */
    const CHAR *MemStop;
    ULONG       SpeedVar;                                       /* variant drawn at each speed */
    BOOLEAN     DrawIdle;                                       /* the last drawing's wait ended idle */
    /* part 5: speeds (gpu.c s_Speed) */
    BOOLEAN     SpeedTried;
    const CHAR *SpeedStop;                                      /* why it stopped early, NULL = all ran */
    ULONG       SpeedN, SpeedGood, SpeedPll, SpeedPllVote, SpeedBaseKhz, SpeedEndKhz, SpeedCxEndUv;
    ULONG       SpeedCfg[GPU_SPEEDS], SpeedKhz[GPU_SPEEDS], SpeedUs[GPU_SPEEDS], SpeedPix[GPU_SPEEDS], SpeedCxUv[GPU_SPEEDS];
    ULONG       DbgStatus, DbgInt, DbgRptr, DbgWptr, DbgCp, DbgFault, DbgProtect, DbgHalt, SmmuVote;
} GPU_TEST;

typedef struct _PLAT {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;          /* hardware access + state */

    /* registry settings */
    ULONG            CfgMaxKhz;     /* 0 = no cap */
    ULONG            CfgMinKhz;
    ULONG            CfgMode;
    ULONG            CfgDisableTurbo;

    /* mappings */
    T550_MMIO        Apcs;          /* 0x0B011000: IPC, mux */
    T550_MMIO        Pll;           /* 0x0B016000: A53 PLL */
    T550_MMIO        MemAcc;        /* 0x01946000 */
    T550_MMIO        Qfprom;        /* 0x00058000 */
    T550_MMIO        Qfprom2;       /* 0x0005C000 */
    T550_MMIO        Saw2;          /* 0x0B012000: L2 SAW2 (checked, never written) */
    T550_SPMI_PERIPH S1;            /* CX   0x11400 */
    T550_SPMI_PERIPH S2;            /* APC  0x11700 */
    T550_SPMI_PERIPH L3;            /* MX   0x14200 */
    T550_SPMI_PERIPH L7;            /* PLL 1.8 V 0x14600 */

    RPM              Rpm;
    TSENS            Tsens;

    /* state found at start */
    BOOLEAN          HwOk;          /* mappings ready, boot state understood */
    BOOLEAN          VoltOk;        /* APC voltage can be set and read back */
    BOOLEAN          TurboOk;       /* MX vote for TURBO confirmed */
    BOOLEAN          PllOk;         /* PLL supplies OK (L7 on, CX vote) */
    BOOLEAN          SensorRailOk;  /* L17 (accelerometer supply) voted on */
    BOOLEAN          PonShutdown;   /* PS_HOLD set to "shut down" for a power-off */
    struct { volatile ULONG *Va; ULONG Pa; } GpuBig[2];     /* full-size pictures of the GPU test (GpuReserve) */
    T550_SPMI_PERIPH Rtc;           /* PM8916 RTC 0x06000 (misc.c, read only) */
    T550_SPMI_PERIPH Pon;           /* PM8916 PON 0x00800 (PS_HOLD reset type) */
    T550_MMIO        Usb;           /* 0x078D9000: USB controller (port watch, PHY settings) */
    T550_MMIO        UsbClk;        /* 0x01841000: GCC USB clocks, status reads only */
    T550_SPMI_PERIPH UsbL7;         /* USB PHY 1.8 V    0x14600 */
    T550_SPMI_PERIPH UsbL13;        /* USB PHY 3.075 V  0x14C00 */
    UCHAR            UsbLdoMode[2]; /* PMIC mode registers of L7, L13 before the vote */
    BOOLEAN          UsbLdoVoted;
    ULONG            BootCfg;       /* mux CFG at start */
    ULONG            BootApcUv;
    ULONG            BootCxUv;
    ULONG            BootMxUv;
    ULONG            BootMemAcc;
    ULONG            BootKhz;
    ULONG            BootIdx;
    UCHAR            ApcRange;      /* 0: 12.5 mV steps from 375 mV, 1: 25 mV steps from 750 mV */
    UCHAR            ApcType, ApcSubtype, ApcStepCtrl;
    ULONG            Saw2Version, Saw2Id, Saw2SpmCtl, Saw2AvsCtl, Saw2Vctl, Saw2PmicSts;
    CHAR             NoVoltReason[64];
    CHAR             NoTurboReason[64];
    ULONG            ApcStepRate;   /* uV per us (stock formula) */

    /* fuses */
    ULONG            FuseRow27Lo, FuseRow27Hi, FuseRow0Hi, FuseRow1Hi;
    LONG             FuseSteps[4];  /* signed open-loop steps per fuse corner */
    ULONG            SpeedBin;
    BOOLEAN          CprDisabledFuse;
    BOOLEAN          MemAccOverride;
    ULONG            CornerUv[4];   /* open-loop voltage per fuse corner (1..3) */
    ULONG            MemAccMap[4];  /* per fuse corner */

    /* current operating point */
    ULONG            CurIdx;
    ULONG            CurApcUv;
    ULONG            CurFuse;       /* fuse corner the voltage/mem-acc is set for */
    ULONG            MxVote;        /* current RPM corner vote for MX, 0 = none */
    ULONG            CxVote;
    ULONG            MxFloor;       /* lowest MX vote that keeps L3 >= boot level */
    ULONG            CxFloor;
    KGUARDED_MUTEX   GpuLock;       /* before Lock; protects the three below */
    VOID           (*GpuDrop)(PVOID Context);   /* t550disp runs the graphics chip at 400 MHz: CX stays up */
    PVOID            GpuContext;
    PVOID            GpuCallback, GpuReg;
    LONG             GpuDegC;
    BOOLEAN          GpuStopping;
    ULONG            GpuAsked;
    ULONGLONG        TurboLeftUs;   /* time the CPU left TURBO (for MX hysteresis) */
    ULONG            MaxIdxAllowed; /* hardware/fuse limit (overclock indices only when switched on) */

    /* governor */
    T550_WORKER      Worker;
    BOOLEAN          WorkerRunning;
    /* signals of t550touch and t550disp (t550sig.h) */
    PCALLBACK_OBJECT BoostCb;
    PVOID            BoostReg;
    volatile LONG64  TouchUs, PictureUs;    /* the last touch, the last picture */
    ULONG            PictureRun;    /* pictures in a row, each soon after the one before */
    volatile ULONG   TouchIdx, PictureIdx;  /* what they get, worked out at every tick; 0 = nothing */
    volatile LONG    Kicked;
    ULONG            Kicks;
    ULONGLONG        TouchTimeUs, PictureTimeUs;    /* how long they have kept the speed up */
    ULONG            NumCpu;
    PVOID            PerfBuf;
    ULONG            PerfBufSize;
    PVOID            PrevPerf;
    ULONGLONG        LastSampleUs;
    ULONG            Load;          /* max per-CPU load, percent */
    ULONG            LoadCpu[8];
    ULONGLONG        HoldUntilUs;   /* min_sample_time */
    ULONGLONG        HispeedSinceUs;
    ULONG            TickCount;
    ULONG            ThermalCapIdx;
    ULONG            ThermalFloorIdx;
    LONG             CpuTemp;
    BOOLEAN          CpuTempValid;
    BOOLEAN          Hot105;
    ULONG            Transitions;
    ULONG            Failures;
    ULONGLONG        TimeInIdxUs[NFREQ];
    ULONGLONG        IdxSinceUs;
    volatile LONG    Mode;          /* T550_PLAT_MODE_* */
    volatile LONG    UserMaxKhz;
    volatile LONG    FixedKhz;      /* speed of the fixed mode */
    ULONG            Profile;       /* PROF_* used by the last tick */
    ULONG            HispeedIdx;    /* of the profile in use */

    /* overclock (owner's setting, off by default) */
    volatile LONG    OcKhz;         /* highest overclock speed, 0 = off */
    volatile LONG    OcUv;          /* VDD_APC for the overclock speeds */
    volatile LONG    OcOn;          /* overclock armed for this session */
    BOOLEAN          OcCrashOff;    /* switched off at start: last session did not end cleanly */
    BOOLEAN          OcHot;
    /* fast memory (mem.c) */
    BOOLEAN          MemWant, MemArmed, MemClosing;
    ULONG            MemKhz;        /* chosen memory clock, 0 = highest */
    volatile ULONG   MemState;      /* MEM_* */
    ULONGLONG        MemAtUs;
    const CHAR      *MemWhy;
    ULONG            LimIdx;        /* highest speed right now ... */
    const CHAR      *LimWhy;        /* ... and what sets it (gov.c) */
    ULONGLONG        OcFromUs;
    ULONG            OcUses;

    /* Windows power settings */
    PVOID            PsReg[5];      /* PoRegisterPowerSettingCallback handles */
    volatile LONG    WinMode;       /* WINMODE_* from the T550 service */
    volatile LONG    SaverOn;       /* battery saver: -1 unknown, 0 off, 1 on */
    volatile LONG    PlanKind;      /* -1 unknown, 0 balanced, 1 high performance, 2 power saver, 3 other */
    volatile LONG    ProcMaxPct;    /* plan "maximum processor state", -1 unknown */
    volatile LONG    ProcMinPct;    /* plan "minimum processor state", -1 unknown */

    /* faults (a failed change no longer stops the governor for good) */
    ULONG            VoltFailRun;
    ULONG            VoltFails;
    ULONG            MuxFails;
    ULONG            MuxFailRun;
    ULONG            UpFailIdx;     /* a speed change up to this index failed ... */
    ULONGLONG        UpFailUntilUs; /* ... so stay below it until then */
    ULONG            LastSpmiStatus;

    /* USB port watch: high or full speed (usbport.h) and plug-in trace */
    T550_WORKER      UsbWorker;
    BOOLEAN          UsbWorkerRunning;
    volatile LONG    UsbForceFs;    /* setting: full speed only */
    volatile LONG    UsbRetest;     /* the setting was switched: forget old results */
    USB_SPEED        UsbSp;         /* protected by UsbLock, like the rest here */
    ULONGLONG        UsbPhyCheckUs; /* last check of the PHY setting */
    ULONG            UsbPhyWrites;
    ULONG            UsbPhyFails;
    UCHAR            UsbTune[4];    /* read back from the PHY */
    UCHAR            UsbMisc;
    USB_TRY          UsbTry[USB_TRY_N];
    ULONG            UsbTries;
    ULONG            UsbFsWrites;
    ULONG            UsbFsRefused;  /* the bit did not read back as written */
    KSPIN_LOCK       UsbScLock;     /* keeps the PORTSC read-check-write from being preempted */
    ULONG            UsbTraces;     /* plug-ins traced */
    ULONG            UsbTraceN;
    BOOLEAN          UsbTracing;
    ULONGLONG        UsbTraceStartUs;
    ULONG            UsbLastSc;
    ULONG            UsbLastCmd;
    KGUARDED_MUTEX   UsbLock;       /* trace (worker) against the status text */
    USB_TRACE_ENTRY  UsbTrace[USB_TRACE_N];
    BOOLEAN          ShutdownRegistered;

    GPU_TEST         Gpu;           /* gpu.c: IOCTL queue only */
    ULONG            GpuLastStep;   /* registry: step the last test of an earlier session reached */
} PLAT, *PPLAT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PLAT, PlatGet)

/* driver.c */
VOID     PlatRegSetFlush(_In_ PCWSTR Name, ULONG Value);

/* gpu.c */
VOID     GpuTest(_Inout_ PPLAT P, _In_opt_ const ULONG *Pm4, _In_opt_ const ULONG *Pfp);
ULONG    GpuCrc32(_In_reads_bytes_(Len) const UCHAR *Data, ULONG Len);
VOID     GpuStatus(_Inout_ PPLAT P, T550_TEXT *T);

/* rpm.c */
NTSTATUS RpmOpen(_Inout_ PPLAT P);
VOID     RpmClose(_Inout_ PPLAT P);
NTSTATUS RpmVoteSet(_Inout_ PPLAT P, ULONG Set, ULONG Type, ULONG Id, _In_reads_(Count) const RPM_KVP *Kvp, ULONG Count);
NTSTATUS RpmVote(_Inout_ PPLAT P, ULONG Type, ULONG Id, _In_reads_(Count) const RPM_KVP *Kvp, ULONG Count);

/* dvfs.c */
NTSTATUS DvfsInit(_Inout_ PPLAT P);
VOID     DvfsDeinit(_Inout_ PPLAT P);
NTSTATUS DvfsSetIndex(_Inout_ PPLAT P, ULONG Idx);
NTSTATUS DvfsVoteMx(_Inout_ PPLAT P, ULONG Corner);
NTSTATUS DvfsVoteCx(_Inout_ PPLAT P, ULONG Corner);   /* P->Lock held */
VOID     DvfsInitVotes(_Inout_ PPLAT P);
VOID     DvfsMaintenance(_Inout_ PPLAT P);
VOID     DvfsRestoreBoot(_Inout_ PPLAT P);
ULONG    DvfsReadApcUv(_Inout_ PPLAT P);
ULONG    PmicLdoUv(_Inout_ PT550_SPMI_PERIPH Ldo, _Out_opt_ BOOLEAN *Enabled);
ULONG    PmicSmpsUv(_Inout_ PT550_SPMI_PERIPH Smps, _Out_opt_ BOOLEAN *Enabled);
VOID     DvfsStatus(_Inout_ PPLAT P, _Inout_ T550_TEXT *T);

/* tsens.c */
NTSTATUS TsensInit(_Inout_ PPLAT P);
VOID     TsensDeinit(_Inout_ PPLAT P);
VOID     TsensRead(_Inout_ PPLAT P);
VOID     TsensStatus(_In_ PPLAT P, _Inout_ T550_TEXT *T);

/* gov.c */
NTSTATUS GovStart(_Inout_ PPLAT P);
VOID     GovStop(_Inout_ PPLAT P);
VOID     GovStatus(_In_ PPLAT P, _Inout_ T550_TEXT *T);
ULONG    GovTopIdx(_In_ PPLAT P);
ULONG    KhzToIdxCeil(ULONG Khz);
ULONG    KhzToIdxFloor(ULONG Khz);
VOID     PowerSettingsRegister(_Inout_ PPLAT P);
VOID     PowerSettingsUnregister(_Inout_ PPLAT P);

/* usb.c */
VOID     UsbConfig(_Inout_ PPLAT P, ULONG FullOnly, ULONG Table, ULONG Failed, ULONG Good);
VOID     UsbRails(_Inout_ PPLAT P);
VOID     UsbWatchStart(_Inout_ PPLAT P);
VOID     UsbWatchStop(_Inout_ PPLAT P);
VOID     UsbRelease(_Inout_ PPLAT P);
VOID     UsbStatus(_Inout_ PPLAT P, _Inout_ T550_TEXT *T);
#define MEM_OFF     0
#define MEM_WAITING 1
#define MEM_FAST    2
#define MEM_FAILED  3
#define MEM_CRASHED 4
const CHAR *MemRequest(_Inout_ PPLAT P);
VOID     MemInit(_Inout_ PPLAT P, ULONG Want, ULONG Armed, ULONG CrashOff);
VOID     MemStart(_Inout_ PPLAT P);
VOID     MemTick(_Inout_ PPLAT P);
VOID     MemClose(_Inout_ PPLAT P);
VOID     MemSet(_Inout_ PPLAT P, BOOLEAN On);
VOID     MemSetKhz(_Inout_ PPLAT P, ULONG Khz);
VOID     MemStatus(_Inout_ PPLAT P, _Inout_ T550_TEXT *T);
VOID     GpuReserve(_Inout_ PPLAT P);
VOID     GpuRelease(_Inout_ PPLAT P);
BOOLEAN  RtcRead(_Inout_ PPLAT P, _Out_ ULONG *Seconds);
VOID     MiscStatus(_Inout_ PPLAT P, _Inout_ T550_TEXT *T);

/* driver.c: a REG_DWORD in the driver's Parameters key (PASSIVE_LEVEL) */
VOID     PlatRegSet(_In_ PCWSTR Name, ULONG Value);

/* dvfs.c (overclock, no voltage control) */
ULONG    DvfsIdxUv(_In_ PPLAT P, ULONG Idx);
BOOLEAN  DvfsOkWithoutVolt(_In_ PPLAT P, ULONG Idx);

#endif /* PLAT_H */
