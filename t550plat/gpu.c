/*
 * gpu.c - SM-T550 GPU test (Adreno 306).  Runs only when the user asks for it.
 *
 * Part 1: switch the GPU's power domain and clocks on at 19.2 MHz (crystal,
 * no PLL, no voltage change), read its identification and status registers,
 * write and read back one scratch register, then put everything back as it was.
 * The GPU gets no microcode and does not touch memory, so its address
 * translation unit is left alone (its global registers may belong to TrustZone).
 *
 * A read from an unclocked block can stop the whole chip.  So: no GPU register
 * is touched before the power domain and every clock report "on", and the step
 * about to be taken is on disk (registry value GpuStep) before it is taken.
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

enum { GPU_NEVER, GPU_MAP, GPU_POWER, GPU_CLOCKS, GPU_READ, GPU_WRITE, GPU_UNDO, GPU_FINISHED };
static const CHAR *const s_Step[] = {"not run yet", "mapping the registers", "switching the power on",
                                     "switching the clocks on", "reading the chip ID", "writing a test value",
                                     "switching everything off again", "finished"};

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

/* PASSIVE_LEVEL, from the sequential IOCTL queue; P->Lock is not held (registry writes) */
VOID GpuTest(PPLAT P)
{
    GPU_TEST *G = &P->Gpu;
    T550_MMIO gcc = {0}, bimc = {0}, gpu = {0};
    struct { PT550_MMIO M; ULONG Off; const CHAR *Name; ULONG Old; BOOLEAN Set; } clk[] = {
        {&gcc, OXILI_AHB_CBCR, "register clock did not start", 0, FALSE},
        {&gcc, OXILI_GFX3D_CBCR, "core clock did not start", 0, FALSE},
        {&gcc, OXILI_GMEM_CBCR, "memory clock did not start", 0, FALSE},
        {&bimc, BIMC_GFX_CBCR, "bus clock 1 did not start", 0, FALSE},
        {&bimc, BIMC_GPU_CBCR, "bus clock 2 did not start", 0, FALSE},
    };
    ULONG    cmd, cfg, gdsc, old, i;
    BOOLEAN  touched = FALSE;
    NTSTATUS s;

    RtlZeroMemory(G, sizeof(*G));
    G->Runs = 1;
    Step(P, GPU_MAP);
    s = T550MmioMap(&gcc, GCC_OXILI_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&bimc, GCC_BIMC_PHYS, 0x1000);
    if (NT_SUCCESS(s)) s = T550MmioMap(&gpu, GPU_PHYS, 0x10000);
    if (!NT_SUCCESS(s)) {
        GpuFail(P, "could not map the registers", (ULONG)s);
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

undo:
    Step(P, GPU_UNDO);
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
    T550MmioUnmap(&gpu);
    T550MmioUnmap(&bimc);
    T550MmioUnmap(&gcc);
    Step(P, GPU_FINISHED);
    if (G->WriteOk) {
        T550Log(&P->Log, "GPU test 1 passed: version %08x", G->Version);
    }
}

VOID GpuStatus(PPLAT P, T550_TEXT *T)
{
    GPU_TEST *G = &P->Gpu;

    if (G->Runs == 0) {
        ULONG n = P->GpuLastStep;

        if (n > GPU_NEVER && n < GPU_FINISHED) {
            T550Text(T, "GPU test 1     : the last test STOPPED the tablet while %s\r\n", s_Step[n]);
        } else {
            T550Text(T, "GPU test 1     : not run since Windows started\r\n");
        }
        return;
    }
    T550Text(T, "GPU test 1     : %s%s\r\n", G->WriteOk ? "PASSED, the GPU answers" : "failed: ",
             G->WriteOk ? "" : (G->Error != NULL ? G->Error : s_Step[min(G->Step, GPU_FINISHED)]));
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
