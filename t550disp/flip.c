/*
 * flip.c - tear-free pictures on the SM-T550 (MSM8916 display unit, MDP5).
 *
 * The firmware (PrePi.c) shows one picture at 0x8E000000 through pipe RGB0 and control path 0. It reserves 8 MB
 * there and one picture takes 3 MB, so a second one fits behind it. A new address goes into SRC0_ADDR; writing the
 * pipe's bit to CTL_FLUSH makes the display unit take it over at the next refresh and clear the bit. These are the
 * same two registers that the firmware writes at every start. Register names and offsets: Linux/Mesa mdp5.xml and
 * mdp5_cfg.c (msm8x16), the same as in Samsung's device tree.
 *
 * Nothing is written unless every check before it has passed; otherwise the driver goes on with one buffer.
 */
#include <ntddk.h>
#include "flip.h"

#define T550_FB         0x8E000000u
#define T550_FB_AREA    0x00800000u     /* reserved by the firmware (DeviceMemoryMap.h, "Display Reserved") */

#define GCC_MDSS        0x0184D000u     /* the page with the display unit's clocks */
#define GDSC            0x078           /* bit 31: power is on */
#define AHB_CBCR        0x07C           /* bit 0: enabled, bit 31: not running */
#define AXI_CBCR        0x080
#define MDP_CBCR        0x088

#define MDP_PHYS        0x01A01000u
#define MDP_SIZE        0x0006B000u
#define CTL0_LAYER0     0x01000         /* bits 9-11: stage of pipe RGB0, 0 = not shown */
#define CTL0_OP         0x01014
#define CTL0_FLUSH      0x01018
#define   FLUSH_RGB0    0x00000008u
#define RGB0_SRC_SIZE   0x14000
#define RGB0_IMG_SIZE   0x14004
#define RGB0_SRC_XY     0x14008
#define RGB0_SRC0_ADDR  0x14014
#define RGB0_STRIDE_A   0x14024
#define RGB0_FORMAT     0x14030
#define RGB0_CURRENT    0x140A4         /* address the pipe reads right now */
#define INTF1_EN        0x6A800         /* bit 0: refreshes the panel */
#define INTF1_COUNT_EN  0x6A8A8         /* 3 = count refreshes and lines (as Linux sets it) */
#define INTF1_FRAMES    0x6A8AC

#define WAIT_MAX_US     100000          /* six refreshes */
#define TRIALS          10

static ULONG Rd(FLIP *F, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(F->Mdp + Off));
}

static VOID Wr(FLIP *F, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(F->Mdp + Off), V);
}

static ULONGLONG NowUs(VOID)
{
    LARGE_INTEGER f, t = KeQueryPerformanceCounter(&f);

    return (ULONGLONG)t.QuadPart / (ULONGLONG)f.QuadPart * 1000000 +
           (ULONGLONG)t.QuadPart % (ULONGLONG)f.QuadPart * 1000000 / (ULONGLONG)f.QuadPart;
}

/* Windows never got this memory */
static BOOLEAN AreaIsReserved(VOID)
{
    PPHYSICAL_MEMORY_RANGE r = MmGetPhysicalMemoryRanges();
    BOOLEAN                ok = TRUE;
    ULONG                  i;

    if (!r)
        return FALSE;
    for (i = 0; r[i].BaseAddress.QuadPart != 0 || r[i].NumberOfBytes.QuadPart != 0; i++) {
        ULONGLONG a = (ULONGLONG)r[i].BaseAddress.QuadPart, e = a + (ULONGLONG)r[i].NumberOfBytes.QuadPart;

        if (a < (ULONGLONG)T550_FB + T550_FB_AREA && e > T550_FB)
            ok = FALSE;
    }
    ExFreePool(r);
    return ok;
}

static VOID SleepMs1(FLIP *F)
{
    LARGE_INTEGER t;

    if (F->Timer) {
        (VOID)ExSetTimer(F->Timer, -10000, 0, NULL);
        (VOID)KeWaitForSingleObject(F->Timer, Executive, KernelMode, FALSE, NULL);
    } else {
        t.QuadPart = -10000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
}

static BOOLEAN WaitTaken(FLIP *F)
{
    ULONGLONG t0 = NowUs(), us;
    BOOLEAN   done;

    for (;;) {
        us = NowUs() - t0;          /* before the look: a long pause of this thread is not a time-out */
        done = (Rd(F, CTL0_FLUSH) & FLUSH_RGB0) == 0;
        if (done || us > WAIT_MAX_US)
            break;
        SleepMs1(F);
    }
    F->WaitUs += us;
    F->LongestWaitUs = max(F->LongestWaitUs, (ULONG)us);
    return done;
}

static VOID Point(FLIP *F, ULONG Pa)
{
    /* the picture has to be in memory before the display unit is told about it */
#if defined(_M_ARM64) || defined(_ARM64_)
    __dsb(_ARM64_BARRIER_SY);
#endif
    KeMemoryBarrier();
    Wr(F, RGB0_SRC0_ADDR, Pa);
    Wr(F, CTL0_FLUSH, FLUSH_RGB0);
}

/* from here on FlipQuick leaves the registers alone. Its owner holds the gate at DISPATCH_LEVEL or above and only for
   two register writes, so this never waits long. */
static VOID Shut(FLIP *F)
{
    while (InterlockedCompareExchange(&F->Gate, GATE_SHUT, GATE_OPEN) == GATE_BUSY)
        YieldProcessor();
}

static VOID Show(FLIP *F, ULONG Which)
{
    Shut(F);
    F->Direct = F->Taken = 0;
    Point(F, F->Pa[Which]);
    F->Front = Which;
}

static BOOLEAN ClocksOn(FLIP *F)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR  *gcc;

    pa.QuadPart = GCC_MDSS;
    gcc = MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!gcc) {
        F->Why = FLIP_MAP;
        return FALSE;
    }
    F->Reg[0] = READ_REGISTER_ULONG((volatile ULONG *)(gcc + GDSC));
    F->Reg[1] = READ_REGISTER_ULONG((volatile ULONG *)(gcc + AHB_CBCR));
    F->Reg[2] = READ_REGISTER_ULONG((volatile ULONG *)(gcc + AXI_CBCR));
    F->Reg[3] = READ_REGISTER_ULONG((volatile ULONG *)(gcc + MDP_CBCR));
    MmUnmapIoSpace((PVOID)gcc, PAGE_SIZE);
    if (!(F->Reg[0] & 0x80000000) || (F->Reg[1] & 0x80000001) != 1 || (F->Reg[2] & 0x80000001) != 1 ||
        (F->Reg[3] & 0x80000001) != 1) {
        F->Why = FLIP_CLOCKS;
        return FALSE;
    }
    return TRUE;
}

/* swaps two equal pictures a few times: invisible, and it shows if and how fast the display unit follows */
/*
 * When is a picture taken over?  The counter of refreshes goes on a few ms later (measured in a trace of 1.0.53: about
 * 5.5).  Windows has to hear of a refresh at the moment of taking over: only then has a picture the whole refresh to get
 * done, and one that is ready a moment before is not told to be late.
 */
static VOID Lead(FLIP *F)
{
    ULONG lead[7], n = 0, i, k;

    for (i = 0; i < ARRAYSIZE(lead); i++) {
        ULONGLONG t0, taken, counted;
        ULONG     f;

        Point(F, F->Pa[F->Front]);              /* the same picture again */
        t0 = NowUs();
        do {
            KeStallExecutionProcessor(10);
            taken = NowUs();
        } while ((Rd(F, CTL0_FLUSH) & FLUSH_RGB0) != 0 && taken - t0 < 40000);
        f = Rd(F, INTF1_FRAMES);
        do {
            KeStallExecutionProcessor(10);
            counted = NowUs();
        } while (Rd(F, INTF1_FRAMES) == f && counted - taken < 40000);
        if (taken - t0 >= 40000 || counted - taken >= 40000)
            continue;
        for (k = n++; k > 0 && lead[k - 1] > (ULONG)(counted - taken); k--)
            lead[k] = lead[k - 1];
        lead[k] = (ULONG)(counted - taken);
    }
    if (n < 5)
        return;
    F->LeadSpread = lead[n - 2] - lead[1];      /* a pause of this thread spoils single ones */
    if (F->LeadSpread < 700 && lead[n / 2] < F->RefreshUs)
        F->LeadUs = lead[n / 2];
}

static BOOLEAN Trial(FLIP *F)
{
    ULONGLONG t0 = 0;
    ULONG     i, n = 0;

    RtlCopyMemory(F->Buf[1], F->Buf[0], F->Size);
    Wr(F, INTF1_COUNT_EN, 3);
    for (i = 0; i < TRIALS; i++) {
        Show(F, F->Front ^ 1);
        if (!WaitTaken(F))
            break;
        if (i == 1) {
            t0 = NowUs();           /* from here on every swap takes one refresh */
            n = Rd(F, INTF1_FRAMES);
        }
    }
    n = Rd(F, INTF1_FRAMES) - n;
    F->Reg[11] = Rd(F, RGB0_CURRENT);
    if (i == TRIALS) {
        const ULONG us = (ULONG)(NowUs() - t0);

        F->RefreshUs = us / (TRIALS - 2);
        F->Counts = n + 1 >= us / 16787 && n <= us / 16787 + 2;     /* a pause of this thread makes both larger */
    }
    if (F->Front != 0) {
        Show(F, 0);
        (VOID)WaitTaken(F);
    }
    if (F->Counts)
        Lead(F);
    F->WaitUs = F->LongestWaitUs = 0;
    return i == TRIALS && F->RefreshUs > 10000 && F->RefreshUs < 25000;
}

static VOID Release(FLIP *F)
{
    Shut(F);
    F->On = FALSE;
    F->Front = 0;
    if (F->Buf[1])
        MmUnmapIoSpace(F->Buf[1], F->Size);
    if (F->Mdp)
        MmUnmapIoSpace((PVOID)F->Mdp, MDP_SIZE);
    if (F->Timer)
        ExDeleteTimer(F->Timer, TRUE, TRUE, NULL);
    F->Buf[0] = F->Buf[1] = NULL;
    F->Mdp = NULL;
    F->Timer = NULL;
}

VOID FlipStart(FLIP *F, UCHAR *Fb, ULONGLONG Pa, ULONG Width, ULONG Height, ULONG Pitch)
{
    PHYSICAL_ADDRESS pa;
    ULONG            wh = Width | (Height << 16), i;
    static const ULONG look[7] = {CTL0_LAYER0, CTL0_OP, RGB0_SRC_SIZE, RGB0_SRC0_ADDR, RGB0_STRIDE_A, RGB0_FORMAT,
                                  INTF1_EN};

    RtlZeroMemory(F, sizeof(*F));
    if (Pa != T550_FB || Width != 768 || Height != 1024 || Pitch != Width * 4) {
        F->Why = FLIP_SCREEN;       /* also the emulator: these addresses mean nothing there */
        return;
    }
    F->Size = (SIZE_T)Pitch * Height;
    if (F->Size * 2 > T550_FB_AREA || !AreaIsReserved()) {
        F->Why = FLIP_MEMORY;
        return;
    }
    if (!ClocksOn(F))
        return;
    pa.QuadPart = MDP_PHYS;
    F->Mdp = MmMapIoSpaceEx(pa, MDP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = Pa + F->Size;
    F->Buf[0] = Fb;
    F->Buf[1] = MmMapIoSpaceEx(pa, F->Size, PAGE_READWRITE | PAGE_WRITECOMBINE);
    F->Pa[0] = (ULONG)Pa;
    F->Pa[1] = (ULONG)(Pa + F->Size);
    if (!F->Mdp || !F->Buf[1]) {
        Release(F);
        F->Why = FLIP_MAP;
        return;
    }
    F->Timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);
    for (i = 0; i < ARRAYSIZE(look); i++)
        F->Reg[4 + i] = Rd(F, look[i]);
    if ((F->Reg[4] & 0x00000E00) == 0 || F->Reg[6] != wh || Rd(F, RGB0_IMG_SIZE) != wh || Rd(F, RGB0_SRC_XY) != 0 ||
        F->Reg[7] != F->Pa[0] || (F->Reg[8] & 0xFFFF) != Pitch || !(F->Reg[10] & 1) ||
        (Rd(F, CTL0_FLUSH) & FLUSH_RGB0) != 0) {
        Release(F);
        F->Why = FLIP_REGS;
        return;
    }
    if (!Trial(F)) {
        Release(F);
        F->Why = FLIP_TRIAL;
        return;
    }
    F->On = TRUE;
}

VOID FlipStop(FLIP *F)
{
    if (F->On && (F->Front != 0 || F->Direct != 0)) {
        (VOID)WaitTaken(F);
        Show(F, 0);
        (VOID)WaitTaken(F);         /* the next driver, or Windows itself, goes on with buffer 0 */
    }
    Release(F);
}

VOID FlipDirect(FLIP *F, ULONG Pa)
{
    Shut(F);
    F->Direct = Pa;
    Point(F, Pa);
    F->Flips++;
    (VOID)InterlockedExchange(&F->Gate, GATE_OPEN);
}

BOOLEAN FlipQuick(FLIP *F, ULONG Pa)
{
    KIRQL   old = KeGetCurrentIrql();
    BOOLEAN ok;

    if (old < DISPATCH_LEVEL)
        KeRaiseIrql(DISPATCH_LEVEL, &old);
    ok = InterlockedCompareExchange(&F->Gate, GATE_BUSY, GATE_OPEN) == GATE_OPEN;
    if (ok) {
        if (F->Direct != Pa) {
            F->Direct = Pa;
            Point(F, Pa);
            F->Flips++;
        }
        (VOID)InterlockedExchange(&F->Gate, GATE_OPEN);
    }
    if (old < DISPATCH_LEVEL)
        KeLowerIrql(old);
    return ok;
}

/* with the screen's lock: only FlipQuick can come in between, and not while the gate is shut */
ULONG FlipTaken(FLIP *F)
{
    if (F->Direct == 0)
        return 0;
    Shut(F);
    if ((Rd(F, CTL0_FLUSH) & FLUSH_RGB0) == 0) {
        F->Taken = F->Direct;
        F->Open = 0;
    } else if (++F->Open > 30) {    /* half a second: the display unit does not follow any more */
        F->Open = 0;
        F->Why = FLIP_TIMEOUT;
        Show(F, 0);
        F->On = FALSE;              /* one buffer and copies from now on */
        return 0;
    }
    (VOID)InterlockedExchange(&F->Gate, GATE_OPEN);
    return F->Taken;
}

VOID FlipLeave(FLIP *F, BOOLEAN Wait)
{
    if (!F->On || F->Direct == 0)
        return;
    Show(F, F->Front);
    if (Wait)
        (VOID)WaitTaken(F);
}

ULONG FlipFrame(FLIP *F)
{
    return Rd(F, INTF1_FRAMES);
}

BOOLEAN FlipWait(FLIP *F)
{
    if (WaitTaken(F))
        return TRUE;
    F->Why = FLIP_TIMEOUT;
    Show(F, 0);                     /* asked for in any case; the caller goes on with buffer 0 only */
    F->On = FALSE;
    return FALSE;
}

VOID FlipShow(FLIP *F)
{
    Show(F, F->Front ^ 1);
    F->Flips++;
}
