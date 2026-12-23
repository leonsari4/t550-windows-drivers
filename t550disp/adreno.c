/*
 * adreno.c - the Adreno 306 copies, turns and stretches pictures for the full driver mode.
 *
 * Power, clocks, microcode and the start of the command processor are the steps of the GPU test in t550plat/gpu.c,
 * which passed on the tablet (1.0.38), in the same order and with the same values.  The command list (blit_gen.h) is
 * the one of its full-screen copy; tools/gpu/gen.py makes sizes, addresses and the view port exchangeable and checks
 * every formula against the register descriptions.
 *
 * New here: the end of a job is reported by the chip's interrupt (CACHE_FLUSH_TS with the IRQ bit, as Linux does).
 * The fence in memory decides; the interrupt only wakes the waiting thread, so a missing one costs time, not pictures.
 *
 * 266.67 MHz from the 800 MHz PLL: the CX voltage that is always there is enough for it. 400 MHz (AdrenoFast), the
 * most that Samsung uses, only after t550plat has asked for the voltage that the stock kernel uses there.
 */
#include <ntddk.h>
#include <windef.h>
#include "adreno.h"
#include "blit_gen.h"

#define GCC_OXILI_PHYS  0x01859000u
#define   GFX3D_CMD     0x000       /* bit 0 update, bit 1 root on, bit 31 root off (status) */
#define   GFX3D_CFG     0x004       /* divider 4:0, source 10:8 (0 = crystal), mode 13:12 */
#define   CFG_FIELDS    0x0000371Fu
#define   CFG_266MHZ    ((3u << 8) | (2 * 3 - 1))   /* source GPLL0 AUX (800 MHz), divided by 3 */
#define   CFG_400MHZ    ((3u << 8) | (2 * 2 - 1))
#define   OXILI_GDSC    0x01C       /* bit 0 collapse, bit 31 powered */
#define   OXILI_GFX3D   0x020
#define   OXILI_GMEM    0x024
#define   OXILI_AHB     0x028
#define GCC_BIMC_PHYS   0x01831000u
#define   BIMC_GFX      0x024
#define   BIMC_GPU      0x040
#define GPU_PHYS        0x01C00000u
#define GCC_VOTE_PHYS   0x01845000u
#define   PLL_VOTE      0x000       /* bit 0: GPLL0 */
#define   SMMU_VOTE     0x00C
#define   SMMU_VOTES    0x0000300Cu /* 2 GFX_TCU, 3 GFX_TBU, 12 SMMU_CFG, 13 GTCU_AHB */
#define GCC_TBU_PHYS    0x01812000u
#define GCC_GPLL0_PHYS  0x01821000u
#define   GPLL0_STATUS  0x01C       /* bit 17: active */

#define REG(i)          ((ULONG)(i) * 4)
#define RBBM_STATUS     REG(0x030)
#define CP_SCRATCH0     REG(0x578)
#define CP_RB_RPTR      REG(0x1C4)
#define CP_RB_WPTR      REG(0x1C5)
#define PKT3(op, n)     (0xC0000000u | (((ULONG)(n) - 1) << 16) | ((ULONG)(op) << 8))

#define RING_DWORDS     0x2000      /* 32 KiB */
#define FENCE_OFF       0x8000
#define DRAW_OFF        0x10000
#define VS_OFF          (DRAW_OFF + 0x000)
#define FS_OFF          (DRAW_OFF + 0x100)
#define VB_OFF          (DRAW_OFF + 0x400)
#define VB_BYTES        96          /* 6 corners: x y u v */
#define MEM_BYTES       0x20000     /* also the alignment */
#define JOB_WORDS       (AD_BATCH * BLIT_WORDS + 4)
C_ASSERT(JOB_WORDS < RING_DWORDS && sizeof(s_BlitVs) <= 0x100 && sizeof(s_BlitFs) <= 0x300);
C_ASSERT(VB_OFF + AD_BATCH * VB_BYTES <= MEM_BYTES);

#define SPIN_US         300         /* most small copies end within this time */
#define HANG_US         1000000     /* Windows itself gives up after 2 s */

enum { U_ROOT = 1, U_GDSC = 2, U_CLK = 4, U_SMMU = 8, U_PLL = 16, U_RUN = 32 };

static ULONG Rd(const AD_REGION *M, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(M->Va + Off));
}

static VOID Wr(const AD_REGION *M, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(M->Va + Off), V);
}

static BOOLEAN Map(AD_REGION *M, ULONG Phys, SIZE_T Size)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = Phys;
    M->Va = MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
    M->Size = Size;
    return M->Va != NULL;
}

static VOID Unmap(AD_REGION *M)
{
    if (M->Va)
        MmUnmapIoSpace((PVOID)M->Va, M->Size);
    M->Va = NULL;
}

static ULONGLONG NowUs(VOID)
{
    LARGE_INTEGER f, t = KeQueryPerformanceCounter(&f);

    return (ULONGLONG)t.QuadPart / (ULONGLONG)f.QuadPart * 1000000 +
           (ULONGLONG)t.QuadPart % (ULONGLONG)f.QuadPart * 1000000 / (ULONGLONG)f.QuadPart;
}

static BOOLEAN WaitBit(const AD_REGION *M, ULONG Off, ULONG Mask, ULONG Want, ULONG Us)
{
    ULONG i;

    for (i = 0; i <= Us; i += 5) {
        if ((Rd(M, Off) & Mask) == Want)
            return TRUE;
        KeStallExecutionProcessor(5);
    }
    return FALSE;
}

static BOOLEAN Fail(ADRENO *A, ULONG Why, ULONG Value)
{
    A->Why = Why;
    A->WhyValue = Value;
    return FALSE;
}

/* the memory must hold everything before the chip is told about it */
static VOID Barrier(VOID)
{
#if defined(_M_ARM64) || defined(_ARM64_)
    __dsb(_ARM64_BARRIER_SY);
#endif
    KeMemoryBarrier();
}

ULONG AdrenoCrc32(const UCHAR *Data, ULONG Len)
{
    ULONG c = 0xFFFFFFFF, i, k;

    for (i = 0; i < Len; i++) {
        c ^= Data[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* ---- power and clocks ---- */

static const struct { UCHAR Bimc; ULONG Off; } s_Clk[5] = {
    {0, OXILI_AHB}, {0, OXILI_GFX3D}, {0, OXILI_GMEM}, {1, BIMC_GFX}, {1, BIMC_GPU}};

static BOOLEAN SetClock(ADRENO *A, ULONG Cfg)
{
    Wr(&A->Gcc, GFX3D_CFG, Cfg);
    Wr(&A->Gcc, GFX3D_CMD, Rd(&A->Gcc, GFX3D_CMD) | 1);
    return WaitBit(&A->Gcc, GFX3D_CMD, 1, 0, 500) && (Rd(&A->Gcc, GFX3D_CFG) & CFG_FIELDS) == (Cfg & CFG_FIELDS);
}

static BOOLEAN SwitchOn(ADRENO *A)
{
    ULONG i;

    A->OldCmd = Rd(&A->Gcc, GFX3D_CMD);
    A->OldCfg = Rd(&A->Gcc, GFX3D_CFG);
    A->OldGdsc = Rd(&A->Gcc, OXILI_GDSC);
    if ((A->OldGdsc & 0x80000001) == 0x80000000)
        return Fail(A, AD_BUSY, A->OldGdsc);
    /* crystal, 19.2 MHz; the root clock stays on while the power comes up */
    A->Undo |= U_ROOT;
    Wr(&A->Gcc, GFX3D_CFG, A->OldCfg & ~CFG_FIELDS);
    Wr(&A->Gcc, GFX3D_CMD, A->OldCmd | 3);
    if (!WaitBit(&A->Gcc, GFX3D_CMD, 1, 0, 500))
        return Fail(A, AD_CLOCK, Rd(&A->Gcc, GFX3D_CMD));
    Wr(&A->Gcc, GFX3D_CMD, Rd(&A->Gcc, GFX3D_CMD) | 2);
    if (!WaitBit(&A->Gcc, GFX3D_CMD, 0x80000000, 0, 500))
        return Fail(A, AD_CLOCK, Rd(&A->Gcc, GFX3D_CMD));
    A->Undo |= U_GDSC;
    Wr(&A->Gcc, OXILI_GDSC, (A->OldGdsc & ~0x00FFF006u) | 0x00282000);
    Wr(&A->Gcc, OXILI_GDSC, (A->OldGdsc & ~0x00FFF007u) | 0x00282000);
    if (!WaitBit(&A->Gcc, OXILI_GDSC, 0x80000000, 0x80000000, 2000))
        return Fail(A, AD_POWER, Rd(&A->Gcc, OXILI_GDSC));
    KeStallExecutionProcessor(10);
    for (i = 0; i < 5; i++)
        A->OldClk[i] = Rd(s_Clk[i].Bimc ? &A->Bimc : &A->Gcc, s_Clk[i].Off);
    A->Undo |= U_CLK;
    for (i = 0; i < 5; i++) {
        const AD_REGION *m = s_Clk[i].Bimc ? &A->Bimc : &A->Gcc;

        Wr(m, s_Clk[i].Off, A->OldClk[i] | 1);
        if (!WaitBit(m, s_Clk[i].Off, 0x80000000, 0, 500))
            return Fail(A, AD_CLOCKS, i << 28 | (Rd(m, s_Clk[i].Off) & 0xFFFF));
    }
    KeStallExecutionProcessor(10);
    A->Version = Rd(&A->Gpu, 0);
    {
        ULONG old = Rd(&A->Gpu, CP_SCRATCH0), b1, b2;

        Wr(&A->Gpu, CP_SCRATCH0, 0x7550306A);
        b1 = Rd(&A->Gpu, CP_SCRATCH0);
        Wr(&A->Gpu, CP_SCRATCH0, 0x8AAFCF95);
        b2 = Rd(&A->Gpu, CP_SCRATCH0);
        Wr(&A->Gpu, CP_SCRATCH0, old);
        if (b1 != 0x7550306A || b2 != 0x8AAFCF95)
            return Fail(A, AD_REGS, b1);
    }
    return TRUE;
}

static VOID SwitchOff(ADRENO *A)
{
    ULONG i;

    if (A->Undo & U_PLL) {
        Wr(&A->Smmu, PLL_VOTE, (Rd(&A->Smmu, PLL_VOTE) & ~1u) | (A->OldPll & 1));
    }
    if (A->Undo & U_SMMU)
        Wr(&A->Smmu, SMMU_VOTE, (Rd(&A->Smmu, SMMU_VOTE) & ~SMMU_VOTES) | (A->OldVote & SMMU_VOTES));
    if (A->Undo & U_CLK) {
        for (i = 5; i-- > 0;) {
            const AD_REGION *m = s_Clk[i].Bimc ? &A->Bimc : &A->Gcc;

            Wr(m, s_Clk[i].Off, A->OldClk[i]);
            if ((A->OldClk[i] & 1) == 0)
                (VOID)WaitBit(m, s_Clk[i].Off, 0x80000000, 0x80000000, 500);
        }
    }
    if (A->Undo & U_GDSC) {
        Wr(&A->Gcc, OXILI_GDSC, A->OldGdsc);
        if (A->OldGdsc & 1)
            (VOID)WaitBit(&A->Gcc, OXILI_GDSC, 0x80000000, 0, 2000);
    }
    if (A->Undo & U_ROOT) {                     /* the update first, the root off only then */
        Wr(&A->Gcc, GFX3D_CFG, A->OldCfg);
        Wr(&A->Gcc, GFX3D_CMD, A->OldCmd | 3);
        (VOID)WaitBit(&A->Gcc, GFX3D_CMD, 1, 0, 500);
        Wr(&A->Gcc, GFX3D_CMD, A->OldCmd & ~1u);
    }
    A->Undo = 0;
}

/* ---- the command processor ---- */

static BOOLEAN Load(ADRENO *A, const ULONG *Pm4, const ULONG *Pfp)
{
    static const struct { USHORT Reg; ULONG Value; } init[] = {
        {0x1F6, 0x10000000},                                    /* CP_ME_CNTL: halt */
        {0x3049, 0x3}, {0x3034, 0xA}, {0x3035, 0xA},            /* VBIF, a306 */
        {0x088, 0xFFFFFFFF}, {0x012, 0x10}, {0x033, 0x10},      /* busy mask, idle detection */
        {0x020, 0x1}, {0x021, 0xA6FFFFFF},                      /* error reporting */
        {0x100, 0x00030000}, {0x050, 0x00010FFF},               /* power counters, hang detection */
        {0xE82, 0x1}, {0x010, 0xAAAAAAAA},                      /* cache line size, clock gating */
        {0x080, 0x1}, {REG_INT_0_MASK, 0},                      /* counters; interrupts only once everything runs */
    };
    static const ULONG protect[] = {0x63000040, 0x62000080, 0x600000CC, 0x60000108, 0x64000140, 0x66000400, 0x65000700,
                                    0x610007D8, 0x620007E0, 0x61001178, 0x64001180, 0x60003300, 0x6B00C000};
    const AD_REGION *g = &A->Gpu;
    ULONG         i, bad = 0;

    for (i = 0; i < ARRAYSIZE(init); i++)
        Wr(g, REG(init[i].Reg), init[i].Value);
    Wr(g, REG(0x45E), 7);
    for (i = 0; i < ARRAYSIZE(protect); i++)
        Wr(g, REG(0x460 + i), protect[i]);
    Wr(g, REG(0x1FC), 0x0A000000);                              /* CP_DEBUG: dynamic clock off, 128-bit writes */
    Wr(g, REG(0x1F8), 0);
    for (i = 1; i < AD_PM4_BYTES / 4; i++)                      /* the first word of each file is not loaded */
        Wr(g, REG(0x1FA), Pm4[i]);
    Wr(g, REG(0x1C9), 0);
    for (i = 1; i < AD_PFP_BYTES / 4; i++)
        Wr(g, REG(0x1CA), Pfp[i]);
    Wr(g, REG(0x1F9), 0);
    for (i = 1; i < AD_PM4_BYTES / 4; i++)
        bad += Rd(g, REG(0x1FA)) != Pm4[i];
    Wr(g, REG(0x1C9), 0);
    for (i = 1; i < AD_PFP_BYTES / 4; i++)
        bad += Rd(g, REG(0x1CA)) != Pfp[i];
    return bad == 0 ? TRUE : Fail(A, AD_UCODE, bad);
}

/* first the read pointer until it reaches the end, then only RBBM_STATUS (see GpuIdle in t550plat/gpu.c) */
static BOOLEAN Idle(ADRENO *A, ULONG Us)
{
    ULONGLONG t0 = NowUs();

    while (Rd(&A->Gpu, CP_RB_RPTR) != A->Wptr) {
        if (NowUs() - t0 > Us)
            return FALSE;
        KeStallExecutionProcessor(10);
    }
    while (Rd(&A->Gpu, RBBM_STATUS) & 0x80000000) {
        if (NowUs() - t0 > Us)
            return FALSE;
        KeStallExecutionProcessor(10);
    }
    return TRUE;
}

static VOID Put(ADRENO *A, ULONG V)
{
    A->Mem[A->Wptr] = V;
    A->Wptr = (A->Wptr + 1) & (RING_DWORDS - 1);
}

static BOOLEAN Begin(ADRENO *A)
{
    static const ULONG me[] = {0x3F7, 0, 0, 0, 0x80, 0x100, 0x180, 0x6600, 0x150, 0x14E, 0x154, 1, 0, 0, 0, 0, 0};
    ULONG i;

    Wr(&A->Gpu, REG(0x1C1), 0x08000000 | (2 << 8) | 12);        /* CP_RB_CNTL: 32 KiB, no read pointer copy */
    Wr(&A->Gpu, REG(0x1C0), A->Pa);
    Wr(&A->Gpu, REG(0x1D5), 0x000E0602);                        /* CP_QUEUE_THRESHOLDS */
    A->Wptr = 0;
    Put(A, PKT3(0x48, ARRAYSIZE(me)));                          /* CP_ME_INIT */
    for (i = 0; i < ARRAYSIZE(me); i++)
        Put(A, me[i]);
    Barrier();
    A->Undo |= U_RUN;
    Wr(&A->Gpu, REG(0x1F6), 0);                                 /* start the micro engine */
    Wr(&A->Gpu, CP_RB_WPTR, A->Wptr);
    return Idle(A, 200000) ? TRUE : Fail(A, AD_INIT, Rd(&A->Gpu, RBBM_STATUS));
}

/* stops its memory access; only then may the power go and the memory be given back */
static BOOLEAN Halt(ADRENO *A)
{
    Wr(&A->Gpu, REG(REG_INT_0_MASK), 0);
    Wr(&A->Gpu, REG(0x1F6), 0x10000000);                        /* CP_ME_CNTL: halt */
    Wr(&A->Gpu, REG(0x3080), 7);                                /* three ports on the a306 */
    if (!WaitBit(&A->Gpu, REG(0x3081), 7, 7, 20000))
        return FALSE;
    Wr(&A->Gpu, REG(0x018), 1);                                 /* RBBM_SW_RESET_CMD */
    (VOID)Rd(&A->Gpu, REG(0x018));
    Wr(&A->Gpu, REG(0x018), 0);
    A->Undo &= ~(ULONG)U_RUN;
    return TRUE;
}

/* ---- interrupt ---- */

BOOLEAN AdrenoIsr(ADRENO *A)
{
    ULONG st, err;

    if (!A->On)
        return FALSE;                                           /* perhaps no power: a read would stop the system */
    st = Rd(&A->Gpu, REG(REG_INT_0_STATUS)) & A->Mask;
    if (st == 0)
        return FALSE;
    err = st & ~INT_FENCE;
    if (err != 0) {                                             /* reported once; some stay up until a reset */
        A->IrqErrors |= err;
        A->Mask &= ~err;
        Wr(&A->Gpu, REG(REG_INT_0_MASK), A->Mask);
    }
    Wr(&A->Gpu, REG(REG_INT_CLEAR_CMD), st);
    A->Irqs++;
    return TRUE;
}

VOID AdrenoDpc(ADRENO *A)
{
    (VOID)KeSetEvent(&A->Done, IO_NO_INCREMENT, FALSE);
}

/* ---- copies ---- */

/* N / D as a float's bits, cut off after 24 bits; 0 <= N, 0 < D, both below 2^24 */
static ULONG FloatRatio(ULONG N, ULONG D)
{
    ULONGLONG m;
    ULONG     e = 127 + 23;

    if (N == 0)
        return 0;
    m = ((ULONGLONG)N << 32) / D;                               /* N / D * 2^32 */
    e -= 32;
    while (m >= (1u << 24)) {
        m >>= 1;
        e++;
    }
    while (m < (1u << 23)) {
        m <<= 1;
        e--;
    }
    return (e << 23) | ((ULONG)m & 0x7FFFFF);
}

static BOOLEAN Inside(const RECT *r, ULONG W, ULONG H)
{
    return r->left >= 0 && r->top >= 0 && r->left < r->right && r->top < r->bottom && (ULONG)r->right <= W && (ULONG)r->bottom <= H;
}

/* what the command list can do; everything else is left to the processor */
BOOLEAN AdrenoCan(const AD_COPY *C)
{
    ULONGLONG de = (ULONGLONG)C->Dst + (ULONGLONG)C->DstPitch * C->DstH, se = (ULONGLONG)C->Src + (ULONGLONG)C->SrcPitch * C->SrcH;

    if (C->DstW == 0 || C->DstW > 4096 || C->DstH == 0 || C->DstH > 4096 || C->SrcW == 0 || C->SrcW > 4096 || C->SrcH == 0 || C->SrcH > 4096)
        return FALSE;
    if (C->DstPitch < C->DstW * 4 || C->SrcPitch < C->SrcW * 4 || (C->DstPitch | C->SrcPitch) & 127 || C->DstPitch > 16384 || C->SrcPitch > 16384)
        return FALSE;
    if ((C->Dst | C->Src) & 0xFFF || de > 0x100000000ULL || se > 0x100000000ULL)
        return FALSE;
    if (C->Dst < se && C->Src < de)                             /* reads what it writes */
        return FALSE;
    return Inside(&C->DstRect, C->DstW, C->DstH) && Inside(&C->SrcRect, C->SrcW, C->SrcH) &&
           Inside(&C->Clip, C->DstW, C->DstH) && C->Turn >= 1 && C->Turn <= 4;
}

static VOID PutCopy(ADRENO *A, const AD_COPY *C, ULONG Slot)
{
    /* the target's corners in the order of the two triangles, and which source corner each shows: bit 0 right, bit 1 lower */
    static const UCHAR corner[6] = {0, 1, 2, 1, 3, 2};
    static const UCHAR from[5][4] = {{0}, {0, 1, 2, 3}, {1, 3, 0, 2}, {3, 2, 1, 0}, {2, 0, 3, 1}};
    volatile ULONG *vb = A->Mem + (VB_OFF + Slot * VB_BYTES) / 4;
    const ULONG     start = A->Wptr;
    ULONG           i, base[5];

#define AT(i) A->Mem[(start + (i)) & (RING_DWORDS - 1)]
    for (i = 0; i < 6; i++) {
        ULONG c = corner[i], f = from[C->Turn][c];

        vb[4 * i + 0] = FloatRatio((ULONG)(c & 1 ? C->DstRect.right : C->DstRect.left), 8192);
        vb[4 * i + 1] = FloatRatio((ULONG)(c & 2 ? C->DstRect.bottom : C->DstRect.top), 8192);
        vb[4 * i + 2] = FloatRatio((ULONG)(f & 1 ? C->SrcRect.right : C->SrcRect.left), C->SrcW);
        vb[4 * i + 3] = FloatRatio((ULONG)(f & 2 ? C->SrcRect.bottom : C->SrcRect.top), C->SrcH);
    }
    for (i = 0; i < BLIT_WORDS; i++)
        Put(A, s_Blit[i]);
    AT(BLIT_I_FBDIM) = BLIT_FBDIM(C->DstW, C->DstH);
    AT(BLIT_I_BUFINFO) = BLIT_BUFINFO(C->DstPitch / 32, 0);
    AT(BLIT_I_SCREENBR) = BLIT_SCREENBR(C->DstW - 1, C->DstH - 1);
    AT(BLIT_I_RENDER) = BLIT_RENDER((C->DstW + 31) / 32, 0);
    AT(BLIT_I_WINTL) = BLIT_WINTL(C->Clip.left, C->Clip.top);
    AT(BLIT_I_WINBR) = BLIT_WINBR(C->Clip.right - 1, C->Clip.bottom - 1);
    AT(BLIT_I_TEX1) = BLIT_TEX1(C->SrcW, C->SrcH);
    AT(BLIT_I_TEX2) = BLIT_TEX2(C->SrcPitch, 0);
    base[0] = C->Dst;
    base[1] = C->Src;
    base[2] = A->Pa + VS_OFF;
    base[3] = A->Pa + FS_OFF;
    base[4] = A->Pa + VB_OFF + Slot * VB_BYTES;
    for (i = 0; i < ARRAYSIZE(s_BlitAddr); i++)
        AT(s_BlitAddr[i].Index) = (base[s_BlitAddr[i].Where] >> s_BlitAddr[i].Shr) | s_BlitAddr[i].Or;
#undef AT
}

/* tells the chip about everything in the ring and waits until it is done */
static BOOLEAN Go(ADRENO *A)
{
    volatile ULONG *fence = A->Mem + FENCE_OFF / 4;
    const ULONG     seq = ++A->Seq;
    ULONGLONG       t0, us;

    Put(A, PKT3(0x46, 3));                                      /* CP_EVENT_WRITE */
    Put(A, 0x80000000 | 4);                                     /* with an interrupt: CACHE_FLUSH_TS */
    Put(A, A->Pa + FENCE_OFF);
    Put(A, seq);
    KeClearEvent(&A->Done);
    Barrier();
    t0 = NowUs();
    Wr(&A->Gpu, CP_RB_WPTR, A->Wptr);
    for (;;) {
        us = NowUs() - t0;                                      /* before the look: a pause of this thread is no hang */
        if (*fence == seq)
            break;
        if (us > HANG_US) {
            (VOID)Fail(A, AD_HANG, Rd(&A->Gpu, RBBM_STATUS));
            AdrenoStop(A);
            return FALSE;
        }
        if (us < SPIN_US) {
            KeStallExecutionProcessor(5);
        } else {
            LARGE_INTEGER t;

            t.QuadPart = -10000;                                /* 1 ms, in case the interrupt does not come */
            (VOID)KeWaitForSingleObject(&A->Done, Executive, KernelMode, FALSE, &t);
        }
    }
    KeMemoryBarrier();
    A->Batches++;
    A->SumUs += us;
    A->LongestUs = max(A->LongestUs, (ULONG)us);
    return TRUE;
}

BOOLEAN AdrenoCopy(ADRENO *A, const AD_COPY *C, ULONG N)
{
    ULONG i;

    if (!A->On || N == 0 || N > AD_BATCH)
        return FALSE;
    for (i = 0; i < N; i++)
        PutCopy(A, &C[i], i);
    if (!Go(A))
        return FALSE;
    A->Copies += N;
    return TRUE;
}

BOOLEAN AdrenoRun(ADRENO *A, const ULONG *Words, ULONG N)
{
    ULONG i;

    C_ASSERT(AD_WORDS + 4 < RING_DWORDS);
    if (!A->On || N == 0 || N > AD_WORDS)
        return FALSE;
    for (i = 0; i < N; i++)
        Put(A, Words[i]);
    if (!Go(A))
        return FALSE;
    A->Lists++;
    return TRUE;
}

/* a small turned copy with a pattern: wrong pictures are found here and not on the screen */
#define TRIAL_SRC       (DRAW_OFF + 0x4000)     /* 32 x 24, pitch 128 */
#define TRIAL_DST       (DRAW_OFF + 0x8000)     /* 64 x 48, pitch 256 */
#define TRIAL_GUARD     0x6A6A6A6Au
#define TRIAL_PIXEL(x, y) (0xA5000000u | (ULONG)(y) << 12 | (ULONG)(x) << 2 | 1u)

static BOOLEAN Trial(ADRENO *A)
{
    volatile ULONG *s = A->Mem + TRIAL_SRC / 4, *d = A->Mem + TRIAL_DST / 4;
    ULONG           turn, x, y, i, bad = 0;

    for (y = 0; y < 24; y++)
        for (x = 0; x < 32; x++)
            s[y * 32 + x] = TRIAL_PIXEL(x, y);
    for (turn = 1; turn <= 4; turn++) {
        const LONG w = turn & 1 ? 32 : 24, h = turn & 1 ? 24 : 32;
        AD_COPY    c;

        for (i = 0; i < 64 * 48; i++)
            d[i] = TRIAL_GUARD;
        RtlZeroMemory(&c, sizeof(c));
        c.Dst = A->Pa + TRIAL_DST;
        c.DstPitch = 256;
        c.DstW = 64;
        c.DstH = 48;
        c.Src = A->Pa + TRIAL_SRC;
        c.SrcPitch = 128;
        c.SrcW = 32;
        c.SrcH = 24;
        c.SrcRect.right = 32;
        c.SrcRect.bottom = 24;
        c.DstRect.left = 5;
        c.DstRect.top = 9;
        c.DstRect.right = 5 + w;
        c.DstRect.bottom = 9 + h;
        c.Clip = c.DstRect;
        c.Clip.left += 3;                       /* without the first three columns and the last two rows */
        c.Clip.bottom -= 2;
        c.Turn = turn;
        if (!AdrenoCopy(A, &c, 1))
            return FALSE;
        for (y = 0; y < 48; y++) {
            for (x = 0; x < 64; x++) {
                LONG  u = (LONG)x - 5, v = (LONG)y - 9;
                ULONG want = TRIAL_GUARD;

                if (u >= 3 && u < w && v >= 0 && v < h - 2)
                    want = turn == 1 ? TRIAL_PIXEL(u, v) : turn == 2 ? TRIAL_PIXEL(h - 1 - v, u) :
                           turn == 3 ? TRIAL_PIXEL(w - 1 - u, h - 1 - v) : TRIAL_PIXEL(v, w - 1 - u);
                if (d[y * 64 + x] != want)
                    bad++;
            }
        }
        if (bad != 0)
            return Fail(A, AD_TRIAL, turn << 28 | bad);
    }
    return TRUE;
}

/* ---- start and stop ---- */

BOOLEAN AdrenoStart(ADRENO *A, const ULONG *Pm4, const ULONG *Pfp)
{
    static const USHORT votes[] = {0x20, 0x10, 0x38, 0x44};     /* CBCRs of the four voted clocks */
    PHYSICAL_ADDRESS    lo, hi, edge;
    AD_REGION           pll = {0};
    ULONG               i, st;

    RtlZeroMemory(A, sizeof(*A));
    KeInitializeEvent(&A->Done, SynchronizationEvent, FALSE);
    lo.QuadPart = 0;
    hi.QuadPart = 0xFFFFFFFF;
    edge.QuadPart = MEM_BYTES;                                  /* the ring has to be aligned to its size */
    A->Mem = (volatile ULONG *)MmAllocateContiguousMemorySpecifyCache(MEM_BYTES, lo, hi, edge, MmNonCached);
    if (!A->Mem || !Map(&A->Gcc, GCC_OXILI_PHYS, 0x1000) || !Map(&A->Bimc, GCC_BIMC_PHYS, 0x1000) ||
        !Map(&A->Gpu, GPU_PHYS, 0x10000) || !Map(&A->Smmu, GCC_VOTE_PHYS, 0x1000) || !Map(&A->Tbu, GCC_TBU_PHYS, 0x1000)) {
        (VOID)Fail(A, AD_MAP, 0);
        goto fail;
    }
    A->Pa = MmGetPhysicalAddress((PVOID)A->Mem).LowPart;
    /* uncached: plain 32-bit writes only */
    for (i = 0; i < MEM_BYTES / 4; i++)
        A->Mem[i] = i < RING_DWORDS ? 0x80000000 : 0;           /* empty packets */
    for (i = 0; i < ARRAYSIZE(s_BlitVs); i++)
        A->Mem[VS_OFF / 4 + i] = s_BlitVs[i];
    for (i = 0; i < ARRAYSIZE(s_BlitFs); i++)
        A->Mem[FS_OFF / 4 + i] = s_BlitFs[i];

    if (!SwitchOn(A) || !Load(A, Pm4, Pfp))
        goto fail;
    A->OldVote = Rd(&A->Smmu, SMMU_VOTE);
    A->Undo |= U_SMMU;
    Wr(&A->Smmu, SMMU_VOTE, A->OldVote | SMMU_VOTES);
    for (i = 0; i < ARRAYSIZE(votes); i++) {
        if (!WaitBit(&A->Tbu, votes[i], 0x80000000, 0, 500)) {
            (VOID)Fail(A, AD_SMMU, votes[i]);
            goto fail;
        }
    }
    if (!Begin(A))
        goto fail;
    if (!Map(&pll, GCC_GPLL0_PHYS, 0x1000)) {
        (VOID)Fail(A, AD_MAP, 1);
        goto fail;
    }
    st = Rd(&pll, GPLL0_STATUS);
    Unmap(&pll);
    if (!(st & (1u << 17))) {
        (VOID)Fail(A, AD_SPEED, st);
        goto fail;
    }
    A->OldPll = Rd(&A->Smmu, PLL_VOTE);
    A->Undo |= U_PLL;
    Wr(&A->Smmu, PLL_VOTE, A->OldPll | 1);
    if (!SetClock(A, (A->OldCfg & ~CFG_FIELDS) | CFG_266MHZ)) {
        (VOID)Fail(A, AD_SPEED, Rd(&A->Gcc, GFX3D_CFG));
        goto fail;
    }
    Wr(&A->Gpu, REG(REG_INT_CLEAR_CMD), 0xFFFFFFFF);
    A->Mask = INT_MASK;
    (VOID)InterlockedExchange(&A->On, 1);
    Wr(&A->Gpu, REG(REG_INT_0_MASK), A->Mask);
    if (Trial(A))
        return TRUE;
fail:
    AdrenoStop(A);
    return FALSE;
}

BOOLEAN AdrenoFast(ADRENO *A, BOOLEAN Fast)
{
    const ULONG rest = A->OldCfg & ~CFG_FIELDS;

    if (!A->On)
        return !Fast;                                           /* off: it starts with 266 MHz */
    if (A->Fast == Fast)
        return TRUE;
    if (!WaitBit(&A->Gpu, RBBM_STATUS, 0x80000000, 0, 2000)) {  /* the last job's end came before the last block is idle */
        A->FastWhy = AD_FAST_BUSY;
        return FALSE;
    }
    if (!Fast) {
        if (!SetClock(A, rest | CFG_266MHZ))
            return FALSE;
        A->Fast = FALSE;
        return TRUE;
    }
    A->FastWhy = AD_FAST_CLOCK;
    if (SetClock(A, rest | CFG_400MHZ)) {
        A->Fast = TRUE;
        A->FastWhy = AD_FAST_WRONG;
        if (Trial(A)) {
            A->FastWhy = 0;
            return TRUE;
        }
        if (!A->On)
            return FALSE;                                       /* it hung and is off */
        A->Why = A->WhyValue = 0;                               /* wrong only at this speed */
    }
    (VOID)SetClock(A, rest | CFG_266MHZ);
    A->Fast = FALSE;
    return FALSE;
}

/* Why and the counters stay for the report */
VOID AdrenoStop(ADRENO *A)
{
    if (A->LeftOn)
        return;
    if (A->Undo & U_RUN) {
        if (!Halt(A)) {
            (VOID)InterlockedExchange(&A->On, 0);
            A->LeftOn = TRUE;                                   /* it may still write: everything stays as it is */
            return;
        }
        (VOID)InterlockedExchange(&A->On, 0);
    }
    KeStallExecutionProcessor(50);                              /* an interrupt routine on another core may just be reading */
    /* the crystal again before the fast source loses its vote */
    if (A->Undo & U_PLL)
        (VOID)SetClock(A, A->OldCfg & ~CFG_FIELDS);
    A->Fast = FALSE;
    SwitchOff(A);
    if (A->Mem)
        MmFreeContiguousMemorySpecifyCache((PVOID)A->Mem, MEM_BYTES, MmNonCached);
    A->Mem = NULL;
    Unmap(&A->Tbu);
    Unmap(&A->Smmu);
    Unmap(&A->Gpu);
    Unmap(&A->Bimc);
    Unmap(&A->Gcc);
}
