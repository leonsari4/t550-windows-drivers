/*
 * gpu.c - SM-T550 GPU test (Adreno 306).  Runs only when the user asks for it.
 *
 * Part 1: switch the GPU's power domain and clocks on at 19.2 MHz (crystal,
 * no PLL, no voltage change), read its identification and status registers,
 * write and read back one scratch register, then put everything back as it was.
 *
 * Part 2 (only with the microcode the app sends): also load the command
 * processor's microcode and compare it, then let the GPU run a small command
 * list from memory: CP_ME_INIT, one register write, two memory writes.  The
 * order and values are those of a3xx_hw_init / a3xx_submit in a3xx_gpu.c.
 * The GPU's address translation unit is left alone (its registers may belong
 * to TrustZone): it is expected to pass addresses through, which is what this
 * part finds out.  Only its clocks are requested.  Before the power goes off
 * the GPU's three memory ports must report "stopped"; if they do not, the GPU
 * stays on and its memory stays reserved until Windows restarts.
 *
 * A read from an unclocked block can stop the whole chip.  So: no GPU register
 * is touched before the power domain and every clock report "on", and the step
 * about to be taken is on disk (registry value GpuStep) before it is taken.
 *
 * Part 3 (with part 2): measures where the time goes.  On the tablet the few
 * commands of part 2 took 27-67 ms at 19.2 MHz.  1.0.20 found: the commands are
 * read in 2-21 us, but RBBM_STATUS stayed busy (HI, CP_NRT, VBIF) for 43-94 ms
 * while the wait kept reading the CP's read pointer; CP_RB_WPTR_DELAY reads
 * 0xDEAFBEAD (no such register).  The wait now works like Linux (read pointer
 * first, then only RBBM_STATUS) and records how RBBM_STATUS changes; two more
 * small batches compare 10 us and 200 us between reads.
 *
 * Clock registers: stock kernel clock-gcc-8916.c; power domain: stock device
 * tree (0x0185901C) and gdsc.c; GPU registers: a3xx.xml (index x 4).
 */
#include "plat.h"

#define GCC_OXILI_PHYS      0x01859000ULL
#define   GFX3D_CMD         0x000       /* bit 0 update, bit 1 root on, bit 31 root off (status) */
#define   GFX3D_CFG         0x004       /* divider 4:0, source 10:8 (0 = crystal), mode 13:12 */
#define   CFG_FIELDS        0x0000371F
#define   OXILI_GDSC        0x01C       /* bit 0 collapse, bit 31 powered */
#define   OXILI_GFX3D_CBCR  0x020
#define   OXILI_GMEM_CBCR   0x024
#define   OXILI_AHB_CBCR    0x028
#define GCC_BIMC_PHYS       0x01831000ULL
#define   BIMC_GFX_CBCR     0x024
#define   BIMC_GPU_CBCR     0x040
#define GPU_PHYS            0x01C00000ULL
#define   RBBM_HW_VERSION   (0x000 * 4)
#define   RBBM_HW_RELEASE   (0x001 * 4)
#define   RBBM_HW_CONFIG    (0x002 * 4)
#define   RBBM_STATUS       (0x030 * 4)
#define   RBBM_INT_STATUS   (0x064 * 4)
#define   CP_SCRATCH0       (0x578 * 4)
#define   REG(i)            ((ULONG)(i) * 4)
#define GCC_SMMU_PHYS       0x01845000ULL
#define   SMMU_ENA_VOTE     0x00C
#define   SMMU_VOTES        0x0000300C  /* 2 GFX_TCU, 3 GFX_TBU, 12 SMMU_CFG, 13 GTCU_AHB */
#define GCC_TBU_PHYS        0x01812000ULL

#define RING_BYTES          0x8000
#define RING_DWORDS         (RING_BYTES / 4)
#define FENCE_OFF           RING_BYTES
#define MEM_BYTES           0x10000
#define VAL_SCRATCH         0x55AA3060
#define VAL_MEM             0x306C0DE1
#define VAL_FENCE           0x7E577E57
#define VAL_GUARD           0x6A6A6A6A
#define PKT0(reg, n)        ((((ULONG)(n) - 1) << 16) | (ULONG)(reg))
#define PKT3(op, n)         (0xC0000000u | (((ULONG)(n) - 1) << 16) | ((ULONG)(op) << 8))

enum { GPU_NEVER, GPU_MAP, GPU_POWER, GPU_CLOCKS, GPU_READ, GPU_WRITE, GPU_UNDO, GPU_FINISHED,
       GPU_UCODE, GPU_SMMU, GPU_INIT, GPU_RUN, GPU_HALT, GPU_STEPS };   /* order of the numbers: registry, keep */
static const CHAR *const s_Step[] = {"not run yet", "mapping the registers", "switching the power on",
                                     "switching the clocks on", "reading the chip ID", "writing a test value",
                                     "switching everything off again", "finished",
                                     "loading the microcode", "switching the memory unit's clocks on",
                                     "starting the command processor", "running commands",
                                     "stopping the GPU's memory access"};

static BOOLEAN WaitBit(PT550_MMIO M, ULONG Off, ULONG Mask, ULONG Want, ULONG Us)
{
    ULONG i;

    for (i = 0; i <= Us; i += 5) {
        if ((T550Rd(M, Off) & Mask) == Want) {
            return TRUE;
        }
        T550DelayUs(5);
    }
    return FALSE;
}

static VOID Step(PPLAT P, ULONG N)
{
    P->Gpu.Step = N;
    PlatRegSetFlush(L"GpuStep", N);
}

static VOID GpuFail(PPLAT P, const CHAR *Why, ULONG Value)
{
    P->Gpu.Error = Why;
    P->Gpu.ErrorValue = Value;
    T550Log(&P->Log, "GPU test: %s (%08x)", Why, Value);
}

ULONG GpuCrc32(const UCHAR *Data, ULONG Len)
{
    ULONG c = 0xFFFFFFFF, i, k;

    for (i = 0; i < Len; i++) {
        c ^= Data[i];
        for (k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        }
    }
    return ~c;
}

/*
 * waits until the GPU took all commands and is idle; FALSE after 200 ms.  Like adreno_idle + a3xx_idle: first
 * the read pointer (a CP register) until it reaches Wptr, then ONLY RBBM_STATUS.  1.0.20 showed why: reading
 * the CP register on every turn kept HI_BUSY / CP_NRT_BUSY up for 43-94 ms after the commands were done.
 * Idx (0..3) selects the record: read pointer reached (IdleRptrUs, ~0 = never), bit 30 GPU_BUSY_NOHC clear
 * (IdleNohcUs), bit 31 GPU_BUSY clear (IdleBusyUs), busy bits seen meanwhile (IdleBits), and the first 8
 * changes of RBBM_STATUS (Trace*).  PollUs: pause between two reads.
 */
static BOOLEAN GpuIdle(GPU_TEST *G, PT550_MMIO Gpu, ULONG Wptr, ULONG Idx, ULONG PollUs, ULONG *Us)
{
    ULONGLONG t0 = T550NowUs(), t;
    ULONG     last = 0xFFFFFFFF, st;

    G->IdleRptrUs[Idx] = 0xFFFFFFFF;
    G->IdleBusyUs[Idx] = 0xFFFFFFFF;
    G->IdleNohcUs[Idx] = 0xFFFFFFFF;
    G->IdleBits[Idx] = 0;
    G->TraceN[Idx] = 0;
    G->Waits |= 1u << Idx;
    for (;;) {
        t = T550NowUs() - t0;
        if (T550Rd(Gpu, REG(0x1C4)) == Wptr) {
            G->IdleRptrUs[Idx] = (ULONG)t;
            break;
        }
        if (t > 200000) {
            *Us = (ULONG)t;
            return FALSE;
        }
        T550DelayUs(10);
    }
    for (;;) {
        st = T550Rd(Gpu, RBBM_STATUS);
        t = T550NowUs() - t0;
        if (st != last && G->TraceN[Idx] < 8) {
            G->TraceUs[Idx][G->TraceN[Idx]] = (ULONG)t;
            G->TraceSt[Idx][G->TraceN[Idx]] = st;
            G->TraceN[Idx]++;
        }
        last = st;
        G->IdleBits[Idx] |= st;
        if ((st & 0x40000000) == 0 && G->IdleNohcUs[Idx] == 0xFFFFFFFF) {
            G->IdleNohcUs[Idx] = (ULONG)t;
        }
        if ((st & 0x80000000) == 0) {
            G->IdleBusyUs[Idx] = (ULONG)t;
            *Us = (ULONG)t;
            return TRUE;
        }
        if (t > 200000) {
            *Us = (ULONG)t;
            return FALSE;
        }
        T550DelayUs(PollUs);
    }
}

static VOID GpuDebug(GPU_TEST *G, PT550_MMIO Gpu, ULONG Wptr)
{
    G->DbgStatus = T550Rd(Gpu, RBBM_STATUS);
    G->DbgInt = T550Rd(Gpu, RBBM_INT_STATUS);
    G->DbgRptr = T550Rd(Gpu, REG(0x1C4));
    G->DbgWptr = Wptr;
    G->DbgCp = T550Rd(Gpu, REG(0x47F));
    G->DbgFault = T550Rd(Gpu, REG(0x45C));
    G->DbgProtect = T550Rd(Gpu, REG(0x45F));
}

/* registers and microcode; the command processor stays halted */
static BOOLEAN GpuLoad(PPLAT P, PT550_MMIO Gpu, const ULONG *Pm4, const ULONG *Pfp)
{
    static const struct { USHORT Reg; ULONG Value; } init[] = {
        {0x1F6, 0x10000000},                                    /* CP_ME_CNTL: halt */
        {0x3049, 0x3}, {0x3034, 0xA}, {0x3035, 0xA},            /* VBIF, a306 */
        {0x088, 0xFFFFFFFF}, {0x012, 0x10}, {0x033, 0x10},      /* busy mask, idle detection */
        {0x020, 0x1}, {0x021, 0xA6FFFFFF},                      /* error reporting */
        {0x100, 0x00030000}, {0x050, 0x00010FFF},               /* power counters, hang detection */
        {0xE82, 0x1}, {0x010, 0xAAAAAAAA},                      /* cache line size, clock gating */
        {0x080, 0x1}, {0x063, 0},                               /* counters; no interrupts: nobody handles them */
    };
    static const ULONG protect[] = {0x63000040, 0x62000080, 0x600000CC, 0x60000108, 0x64000140, 0x66000400, 0x65000700,
                                    0x610007D8, 0x620007E0, 0x61001178, 0x64001180, 0x60003300, 0x6B00C000};
    GPU_TEST *G = &P->Gpu;
    ULONG     i, v;

    for (i = 0; i < ARRAYSIZE(init); i++) {
        T550Wr(Gpu, REG(init[i].Reg), init[i].Value);
    }
    T550Wr(Gpu, REG(0x45E), 7);
    for (i = 0; i < ARRAYSIZE(protect); i++) {
        T550Wr(Gpu, REG(0x460 + i), protect[i]);
    }
    /* the first word of each file is not loaded */
    T550Wr(Gpu, REG(0x1FC), 0x0A000000);                        /* CP_DEBUG: dynamic clock off, 128-bit writes */
    T550Wr(Gpu, REG(0x1F8), 0);
    for (i = 1; i < T550_GPU_PM4_BYTES / 4; i++) {
        T550Wr(Gpu, REG(0x1FA), Pm4[i]);
    }
    T550Wr(Gpu, REG(0x1C9), 0);
    for (i = 1; i < T550_GPU_PFP_BYTES / 4; i++) {
        T550Wr(Gpu, REG(0x1CA), Pfp[i]);
    }
    T550Wr(Gpu, REG(0x1F9), 0);
    for (i = 1; i < T550_GPU_PM4_BYTES / 4; i++) {
        v = T550Rd(Gpu, REG(0x1FA));
        if (v != Pm4[i] && G->BadPm4++ == 0) {
            G->BadIndex = i;
            G->BadValue = v;
        }
    }
    T550Wr(Gpu, REG(0x1C9), 0);
    for (i = 1; i < T550_GPU_PFP_BYTES / 4; i++) {
        v = T550Rd(Gpu, REG(0x1CA));
        if (v != Pfp[i] && G->BadPfp++ == 0 && G->BadPm4 == 0) {
            G->BadIndex = i;
            G->BadValue = v;
        }
    }
    G->UcodeOk = (G->BadPm4 == 0 && G->BadPfp == 0);
    if (!G->UcodeOk) {
        GpuFail(P, "the microcode did not read back correctly, nothing was started", G->BadPm4 + G->BadPfp);
    }
    return G->UcodeOk;
}

/* lets the GPU run; its memory ports must be halted afterwards (GpuHalt), whatever this returns */
static VOID GpuCommands(PPLAT P, PT550_MMIO Gpu, volatile ULONG *Mem, ULONG Pa)
{
    static const ULONG me[] = {0x3F7, 0, 0, 0, 0x80, 0x100, 0x180, 0x6600, 0x150, 0x14E, 0x154, 1, 0, 0, 0, 0, 0};
    GPU_TEST          *G = &P->Gpu;
    volatile ULONG    *fence = Mem + FENCE_OFF / 4;
    ULONG              n = 0, i;

    T550Wr(Gpu, REG(0x1C1), 0x08000000 | (2 << 8) | 12);        /* CP_RB_CNTL: 32 KiB, no read pointer copy */
    T550Wr(Gpu, REG(0x1C0), Pa);
    T550Wr(Gpu, REG(0x1D5), 0x000E0602);                        /* CP_QUEUE_THRESHOLDS */
    T550Wr(Gpu, CP_SCRATCH0 + 8, 0);
    G->WptrDelay = T550Rd(Gpu, REG(0x1C6));                     /* CP_RB_WPTR_DELAY: read only */

    Mem[n++] = PKT3(0x48, ARRAYSIZE(me));                       /* CP_ME_INIT */
    for (i = 0; i < ARRAYSIZE(me); i++) {
        Mem[n++] = me[i];
    }
    KeMemoryBarrier();
    T550Wr(Gpu, REG(0x1F6), 0);                                 /* start the micro engine */
    T550Wr(Gpu, REG(0x1C5), n);
    G->InitOk = GpuIdle(G, Gpu, n, 0, 10, &G->InitUs);
    if (!G->InitOk) {
        GpuDebug(G, Gpu, n);
        GpuFail(P, "the command processor did not start", G->DbgStatus);
        return;
    }

    Step(P, GPU_RUN);
    Mem[n++] = PKT0(0x57A, 1);                                  /* CP_SCRATCH_REG2 */
    Mem[n++] = VAL_SCRATCH;
    Mem[n++] = PKT3(0x3D, 2);                                   /* CP_MEM_WRITE */
    Mem[n++] = Pa + FENCE_OFF + 0x40;
    Mem[n++] = VAL_MEM;
    Mem[n++] = PKT3(0x46, 1);                                   /* CP_EVENT_WRITE: HLSQ_FLUSH */
    Mem[n++] = 7;
    Mem[n++] = PKT3(0x26, 1);                                   /* CP_WAIT_FOR_IDLE */
    Mem[n++] = 0;
    Mem[n++] = PKT3(0x46, 3);                                   /* CP_EVENT_WRITE: CACHE_FLUSH_TS, no interrupt */
    Mem[n++] = 4;
    Mem[n++] = Pa + FENCE_OFF;
    Mem[n++] = VAL_FENCE;
    KeMemoryBarrier();
    T550Wr(Gpu, REG(0x1C5), n);
    G->RunOk = GpuIdle(G, Gpu, n, 1, 10, &G->RunUs);
    for (i = 0; i < 1000 && fence[0] != VAL_FENCE; i++) {
        T550DelayUs(10);
    }
    G->Scratch = T550Rd(Gpu, CP_SCRATCH0 + 8);
    G->MemWrite = fence[0x10];
    G->Fence = fence[0];
    G->Guard = 0;
    for (i = 0; i < (MEM_BYTES - FENCE_OFF) / 4; i++) {
        if (i != 0 && i != 0x10 && fence[i] != VAL_GUARD) {
            G->Guard++;
        }
    }
    GpuDebug(G, Gpu, n);
    if (!G->RunOk) {
        GpuFail(P, "the GPU did not finish its commands", G->DbgStatus);
    } else if (G->Scratch != VAL_SCRATCH) {
        G->RunOk = FALSE;
        GpuFail(P, "the GPU did not write its register", G->Scratch);
    } else if (G->MemWrite != VAL_MEM || G->Fence != VAL_FENCE || G->Guard != 0) {
        G->RunOk = FALSE;
        GpuFail(P, "the GPU's memory writes did not arrive as expected", G->Fence);
    }
    if (!G->RunOk) {
        return;
    }
    /* part 3: the same register write once more, alone: is only the first batch slow? */
    Mem[n++] = PKT0(0x57A, 1);
    Mem[n++] = ~VAL_SCRATCH;
    KeMemoryBarrier();
    T550Wr(Gpu, REG(0x1C5), n);
    G->Run2Ok = GpuIdle(G, Gpu, n, 2, 10, &G->Run2Us);
    G->Scratch2 = T550Rd(Gpu, CP_SCRATCH0 + 8);
    G->Run2Ok = G->Run2Ok && G->Scratch2 == (ULONG)~VAL_SCRATCH;
    if (!G->Run2Ok) {
        return;
    }
    /* and once more with a slower look (200 us between reads): does reading itself keep it busy? */
    Mem[n++] = PKT0(0x57A, 1);
    Mem[n++] = VAL_SCRATCH;
    KeMemoryBarrier();
    T550Wr(Gpu, REG(0x1C5), n);
    G->Run3Ok = GpuIdle(G, Gpu, n, 3, 200, &G->Run3Us) && T550Rd(Gpu, CP_SCRATCH0 + 8) == VAL_SCRATCH;
}

/* stops the GPU's memory access; TRUE = it is safe to switch the GPU off */
static BOOLEAN GpuHalt(PPLAT P, PT550_MMIO Gpu)
{
    Step(P, GPU_HALT);
    T550Wr(Gpu, REG(0x1F6), 0x10000000);                        /* CP_ME_CNTL: halt */
    T550Wr(Gpu, REG(0x3080), 7);                                /* three ports on the a306 */
    if (!WaitBit(Gpu, REG(0x3081), 7, 7, 20000)) {
        P->Gpu.DbgHalt = T550Rd(Gpu, REG(0x3081));
        return FALSE;
    }
    P->Gpu.DbgHalt = 7;
    T550Wr(Gpu, REG(0x018), 1);                                 /* RBBM_SW_RESET_CMD */
    (VOID)T550Rd(Gpu, REG(0x018));
    T550Wr(Gpu, REG(0x018), 0);
    return TRUE;
}

/* PASSIVE_LEVEL, from the sequential IOCTL queue; P->Lock is not held (registry writes) */
VOID GpuTest(PPLAT P, const ULONG *Pm4, const ULONG *Pfp)
{
    GPU_TEST *G = &P->Gpu;
    T550_MMIO gcc = {0}, bimc = {0}, gpu = {0}, smmu = {0}, tbu = {0};
    struct { PT550_MMIO M; ULONG Off; const CHAR *Name; ULONG Old; BOOLEAN Set; } clk[] = {
        {&gcc, OXILI_AHB_CBCR, "register clock did not start", 0, FALSE},
        {&gcc, OXILI_GFX3D_CBCR, "core clock did not start", 0, FALSE},
        {&gcc, OXILI_GMEM_CBCR, "memory clock did not start", 0, FALSE},
        {&bimc, BIMC_GFX_CBCR, "bus clock 1 did not start", 0, FALSE},
        {&bimc, BIMC_GPU_CBCR, "bus clock 2 did not start", 0, FALSE},
    };
    static const USHORT votes[] = {0x20, 0x10, 0x38, 0x44};     /* CBCRs of the four voted clocks */
    ULONG    cmd, cfg, gdsc, old, i, vote = 0, pa = 0;
    BOOLEAN  touched = FALSE, voted = FALSE;
    volatile ULONG *mem = NULL;
    NTSTATUS s;

    if (G->LeftOn) {
        T550Log(&P->Log, "GPU test: the GPU is still on from the last test, restart Windows first");
        return;
    }

    RtlZeroMemory(G, sizeof(*G));
    G->Runs = 1;
    G->Part2 = (Pm4 != NULL && Pfp != NULL);
    Step(P, GPU_MAP);
    s = T550MmioMap(&gcc, GCC_OXILI_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&bimc, GCC_BIMC_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&gpu, GPU_PHYS, 0x10000);
    if (NT_SUCCESS(s) && G->Part2) s = T550MmioMap(&smmu, GCC_SMMU_PHYS, 0x1000);
    if (NT_SUCCESS(s) && G->Part2) s = T550MmioMap(&tbu, GCC_TBU_PHYS, 0x1000);
    if (NT_SUCCESS(s) && G->Part2) {
        PHYSICAL_ADDRESS lo, hi, edge;

        lo.QuadPart = 0;
        hi.QuadPart = 0xFFFFFFFF;
        edge.QuadPart = MEM_BYTES;
        mem = (volatile ULONG *)MmAllocateContiguousMemorySpecifyCache(MEM_BYTES, lo, hi, edge, MmNonCached);
        if (mem == NULL) {
            s = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            pa = MmGetPhysicalAddress((PVOID)mem).LowPart;
            /* uncached: plain 32-bit writes only, no memset */
            for (i = 0; i < MEM_BYTES / 4; i++) {
                mem[i] = i < RING_DWORDS ? 0x80000000 : VAL_GUARD;      /* empty packets, then the guard */
            }
        }
    }
    if (!NT_SUCCESS(s)) {
        GpuFail(P, "could not map the registers or get memory", (ULONG)s);
        goto unmap;
    }

    Step(P, GPU_POWER);
    cmd = T550Rd(&gcc, GFX3D_CMD);
    cfg = T550Rd(&gcc, GFX3D_CFG);
    gdsc = T550Rd(&gcc, OXILI_GDSC);
    G->BootCmd = cmd;
    G->BootCfg = cfg;
    G->BootGdsc = gdsc;
    if ((gdsc & 0x80000001) == 0x80000000) {
        /* somebody uses the GPU already: do not change its speed or switch it off */
        GpuFail(P, "the GPU is already switched on, nothing was changed", gdsc);
        goto unmap;
    }
    touched = TRUE;
    /* speed: crystal, 19.2 MHz; then keep the root clock on while the power comes up */
    T550Wr(&gcc, GFX3D_CFG, cfg & ~CFG_FIELDS);
    T550Wr(&gcc, GFX3D_CMD, cmd | 1);
    if (!WaitBit(&gcc, GFX3D_CMD, 1, 0, 500)) {
        GpuFail(P, "the clock source did not accept its setting", T550Rd(&gcc, GFX3D_CMD));
        goto undo;
    }
    T550Wr(&gcc, GFX3D_CMD, T550Rd(&gcc, GFX3D_CMD) | 2);
    if (!WaitBit(&gcc, GFX3D_CMD, 0x80000000, 0, 500)) {
        GpuFail(P, "the clock source did not start", T550Rd(&gcc, GFX3D_CMD));
        goto undo;
    }
    /* software control, wait times 2 / 8 / 2 as gdsc_init in gdsc.c, then un-collapse */
    T550Wr(&gcc, OXILI_GDSC, (gdsc & ~0x00FFF006u) | 0x00282000);
    T550Wr(&gcc, OXILI_GDSC, (gdsc & ~0x00FFF007u) | 0x00282000);
    if (!WaitBit(&gcc, OXILI_GDSC, 0x80000000, 0x80000000, 2000)) {
        GpuFail(P, "the GPU did not power up", T550Rd(&gcc, OXILI_GDSC));
        goto undo;
    }
    T550DelayUs(10);

    Step(P, GPU_CLOCKS);
    for (i = 0; i < ARRAYSIZE(clk); i++) {
        clk[i].Old = T550Rd(clk[i].M, clk[i].Off);
        clk[i].Set = TRUE;
        T550Wr(clk[i].M, clk[i].Off, clk[i].Old | 1);
        if (!WaitBit(clk[i].M, clk[i].Off, 0x80000000, 0, 500)) {
            GpuFail(P, clk[i].Name, T550Rd(clk[i].M, clk[i].Off));
            goto undo;
        }
    }
    T550DelayUs(10);

    Step(P, GPU_READ);
    G->Version = T550Rd(&gpu, RBBM_HW_VERSION);
    G->Release = T550Rd(&gpu, RBBM_HW_RELEASE);
    G->Config = T550Rd(&gpu, RBBM_HW_CONFIG);
    G->Status = T550Rd(&gpu, RBBM_STATUS);
    G->IntStatus = T550Rd(&gpu, RBBM_INT_STATUS);
    G->HaveId = TRUE;

    Step(P, GPU_WRITE);
    old = T550Rd(&gpu, CP_SCRATCH0);
    T550Wr(&gpu, CP_SCRATCH0, 0x7550306A);
    G->Back1 = T550Rd(&gpu, CP_SCRATCH0);
    T550Wr(&gpu, CP_SCRATCH0, 0x8AAFCF95);
    G->Back2 = T550Rd(&gpu, CP_SCRATCH0);
    T550Wr(&gpu, CP_SCRATCH0, old);
    G->WriteOk = (G->Back1 == 0x7550306A && G->Back2 == 0x8AAFCF95);
    if (!G->WriteOk) {
        GpuFail(P, "the GPU did not keep the test value", G->Back1);
    }
    if (!G->Part2 || !G->WriteOk) {
        goto undo;
    }

    Step(P, GPU_UCODE);
    if (!GpuLoad(P, &gpu, Pm4, Pfp)) {
        goto undo;
    }
    Step(P, GPU_SMMU);
    vote = T550Rd(&smmu, SMMU_ENA_VOTE);
    G->SmmuVote = vote;
    voted = TRUE;
    T550Wr(&smmu, SMMU_ENA_VOTE, vote | SMMU_VOTES);
    for (i = 0; i < ARRAYSIZE(votes); i++) {
        if (!WaitBit(&tbu, votes[i], 0x80000000, 0, 500)) {
            GpuFail(P, "a clock of the memory unit did not start", votes[i]);
            goto undo;
        }
    }
    Step(P, GPU_INIT);
    GpuCommands(P, &gpu, mem, pa);
    if (!GpuHalt(P, &gpu)) {
        G->LeftOn = TRUE;
        G->RunOk = FALSE;
        GpuFail(P, "the GPU did not stop, it stays on until Windows restarts", G->DbgHalt);
        mem = NULL;             /* the GPU may still write there: never give it back */
        goto unmap;
    }

undo:
    Step(P, GPU_UNDO);
    if (voted) {
        T550Wr(&smmu, SMMU_ENA_VOTE, vote);
    }
    for (i = ARRAYSIZE(clk); i-- > 0;) {
        if (clk[i].Set) {
            T550Wr(clk[i].M, clk[i].Off, clk[i].Old);
            if ((clk[i].Old & 1) == 0) {
                (VOID)WaitBit(clk[i].M, clk[i].Off, 0x80000000, 0x80000000, 500);
            }
        }
    }
    if (touched) {
        T550Wr(&gcc, OXILI_GDSC, gdsc);
        if (gdsc & 1) {
            (VOID)WaitBit(&gcc, OXILI_GDSC, 0x80000000, 0, 2000);
        }
        T550Wr(&gcc, GFX3D_CFG, cfg);
        T550Wr(&gcc, GFX3D_CMD, (cmd & ~2u) | 1);
        (VOID)WaitBit(&gcc, GFX3D_CMD, 1, 0, 500);
        if (cmd & 2) {
            T550Wr(&gcc, GFX3D_CMD, T550Rd(&gcc, GFX3D_CMD) | 2);
        }
        G->EndGdsc = T550Rd(&gcc, OXILI_GDSC);
    }
unmap:
    if (mem != NULL) {
        MmFreeContiguousMemorySpecifyCache((PVOID)mem, MEM_BYTES, MmNonCached);
    }
    T550MmioUnmap(&tbu);
    T550MmioUnmap(&smmu);
    T550MmioUnmap(&gpu);
    T550MmioUnmap(&bimc);
    T550MmioUnmap(&gcc);
    Step(P, GPU_FINISHED);
    if (G->WriteOk) {
        T550Log(&P->Log, "GPU test 1 passed: version %08x", G->Version);
    }
    if (G->RunOk) {
        T550Log(&P->Log, "GPU test 2 passed: the GPU ran its commands in %u us", G->RunUs);
    }
}

VOID GpuStatus(PPLAT P, T550_TEXT *T)
{
    GPU_TEST *G = &P->Gpu;

    if (G->Runs == 0) {
        ULONG n = P->GpuLastStep;

        if (n > GPU_NEVER && n < GPU_STEPS && n != GPU_FINISHED) {
            T550Text(T, "GPU test       : the last test STOPPED the tablet while %s\r\n", s_Step[n]);
        } else {
            T550Text(T, "GPU test 1     : not run since Windows started\r\n");
        }
        return;
    }
    T550Text(T, "GPU test 1     : %s%s\r\n", G->WriteOk ? "PASSED, the GPU answers" : "failed: ",
             G->WriteOk ? "" : (G->Error != NULL ? G->Error : s_Step[G->Step < GPU_STEPS ? G->Step : GPU_FINISHED]));
    if (G->Part2) {
        T550Text(T, "GPU test 2     : %s%s\r\n", G->RunOk ? "PASSED, the GPU runs commands" : "failed: ",
                 G->RunOk ? "" : (G->Error != NULL ? G->Error : "not reached"));
        T550Text(T, "GPU microcode  : %s (wrong words %u + %u, first %u = %08x)\r\n",
                 G->UcodeOk ? "loaded and checked" : "not loaded", G->BadPm4, G->BadPfp, G->BadIndex, G->BadValue);
        T550Text(T, "GPU commands   : start %s %u us, run %u us; register %08x memory %08x %08x, stray writes %u\r\n",
                 G->InitOk ? "ok" : "failed", G->InitUs, G->RunUs, G->Scratch, G->MemWrite, G->Fence, G->Guard);
        T550Text(T, "GPU state      : status %08x int %08x read %u write %u cp %08x fault %08x protect %08x stop %x "
                 "votes %08x\r\n", G->DbgStatus, G->DbgInt, G->DbgRptr, G->DbgWptr, G->DbgCp, G->DbgFault,
                 G->DbgProtect, G->DbgHalt, G->SmmuVote);
        if (G->InitUs != 0) {
            static const CHAR *const what[4] = {"start", "run", "run 2", "run 3"};
            ULONG i, k;

            T550Text(T, "GPU timing     : run 2 %s (%08x), run 3 (200 us between reads) %s\r\n",
                     G->Run2Ok ? "ok" : "not done or failed", G->Scratch2, G->Run3Ok ? "ok" : "not done or failed");
            for (i = 0; i < 4; i++) {
                if (!(G->Waits & (1u << i))) {
                    continue;   /* this wait did not happen */
                }
                T550Text(T, "GPU wait %-6s: read after %d us, not busy (without host) %d us, idle %d us (-1 = never), "
                         "bits %08x;",
                         what[i], (LONG)G->IdleRptrUs[i], (LONG)G->IdleNohcUs[i], (LONG)G->IdleBusyUs[i],
                         G->IdleBits[i]);
                for (k = 0; k < G->TraceN[i]; k++) {
                    T550Text(T, " %u:%08x", G->TraceUs[i][k], G->TraceSt[i][k]);
                }
                T550Text(T, "\r\n");
            }
        }
    }
    if (G->Error != NULL) {
        T550Text(T, "GPU error value: %08x\r\n", G->ErrorValue);
    }
    if (G->HaveId) {
        T550Text(T, "GPU registers  : version %08x release %08x config %08x status %08x int %08x\r\n", G->Version,
                 G->Release, G->Config, G->Status, G->IntStatus);
        T550Text(T, "GPU write test : %08x %08x (7550306a 8aafcf95 expected)\r\n", G->Back1, G->Back2);
    }
    T550Text(T, "GPU power      : before: switch %08x clock %08x / %08x; after: switch %08x\r\n", G->BootGdsc,
             G->BootCmd, G->BootCfg, G->EndGdsc);
}
