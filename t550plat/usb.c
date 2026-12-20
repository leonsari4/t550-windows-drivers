/*
 * usb.c - USB port watch of the T550 platform driver.
 *
 * Windows' own EHCI driver runs the controller; this file only looks after
 * what it knows nothing about:
 *
 *  - the two supplies of the USB PHY in high power mode, as Samsung's kernel
 *    sets them before it uses the port (phy-msm-usb.c, msm_hsusb_ldo_enable:
 *    50 mA each for HSUSB_1p8 = PM8916 L7 and HSUSB_3p3 = L13);
 *  - high speed (480 Mbit/s) where the link holds, full speed (12 Mbit/s)
 *    where it does not: rules in usbport.h, here the register access;
 *  - a record of what the port and the PHY did, for the report.
 *
 * A worker looks at the port every 100 ms, and at every system tick for 8 s
 * after something was plugged in or the high-speed link was lost.
 */
#include "plat.h"

#define USB_PHYS                0x078D9000ULL
#define USB_CLK_PHYS            0x01841000ULL   /* GCC, USB_HS block */
#define USB_CLK_SYS_CBCR        0x004           /* core clock branch: bit 31 = off */
#define USB_CLK_SYS_CFG         0x014           /* 0x113 = GPLL0 800 MHz / 10 = 80 MHz */

/* ChipIdea registers (non-LPM layout of the MSM8916 core) */
#define USB_SBUSCFG             0x090
#define USB_AHBMODE             0x098
#define USB_GENCONFIG           0x09C
#define USB_GENCONFIG2          0x0A0
#define USB_USBCMD              0x140
#define USB_USBSTS              0x144
#define USB_ULPI                0x170
#define USB_PORTSC              0x184
#define USB_USBMODE             0x1A8
#define USB_PHY_CTRL            0x240
#define   PHY_POR               0x00000001

#define ULPI_WAKEUP             0x80000000
#define ULPI_RUN                0x40000000
#define ULPI_WRITE              0x20000000

/* ULPI registers */
#define PHY_FUNC_CTRL_SET       0x05
#define PHY_FUNC_CTRL_CLR       0x06
#define PHY_OTG_CTRL_SET        0x0B
#define PHY_INT_STATUS          0x13
#define PHY_INT_LATCH           0x14        /* cleared by reading */
#define   PHY_INT_HOSTDISC      0x01
#define   PHY_INT_VBUSVALID     0x02
#define PHY_DEBUG               0x15
#define PHY_TUNE                0x80
#define PHY_MISC_A              0x96
#define PHY_MISC_A_SET          0x97

#define PMIC_LDO_MODE           0x45        /* bit 7: high power mode */
#define USB_PHY_LOAD_MA         50          /* USB_PHY_1P8_HPM_LOAD / USB_PHY_3P3_HPM_LOAD */

#define USB_IDLE_US             100000      /* watch for a plug-in */
#define USB_TRACE_PERIOD_US     4000        /* while tracing (rounded up to the system tick) */
#define USB_TRACE_LEN_US        8000000
#define USB_PHY_CHECK_US        5000000     /* port empty: is the PHY setting still there? */
#define USB_PHY_MAX_FAILS       5           /* then no more PHY writes: full speed */

/* ------------------------------------------------------------------ */
/* PHY supplies                                                       */
/* ------------------------------------------------------------------ */

static const struct {
    ULONG Id;
    ULONG Base;
    ULONG Uv;           /* stock device tree: minimum = maximum */
} g_UsbLdo[2] = {{7, 0x14600, 1800000}, {13, 0x14C00, 3075000}};

/* P->Lock held, RPM channel open */
VOID UsbRails(PPLAT P)
{
    ULONG i;

    P->UsbLdoVoted = TRUE;
    for (i = 0; i < ARRAYSIZE(g_UsbLdo); i++) {
        PT550_SPMI_PERIPH h = (i == 0) ? &P->UsbL7 : &P->UsbL13;
        RPM_KVP           kv[3];
        BOOLEAN           en = FALSE;
        UCHAR             mode = 0;
        ULONG             uv;
        NTSTATUS          s = STATUS_SUCCESS;

        if (!h->Open) {
            s = T550SpmiOpen(h, g_UsbLdo[i].Base);
        }
        if (NT_SUCCESS(s)) {
            s = T550SpmiRead(h, PMIC_LDO_MODE, &P->UsbLdoMode[i]);
        }
        uv = NT_SUCCESS(s) ? PmicLdoUv(h, &en) : 0;
        if (uv != g_UsbLdo[i].Uv) {
            /* not what the stock kernel has here: do not touch it */
            T550Log(&P->Log, "USB: L%u reads %u uV, expected %u (0x%08x) - left alone", g_UsbLdo[i].Id, uv,
                    g_UsbLdo[i].Uv, s);
            P->UsbLdoVoted = FALSE;
            continue;
        }
        kv[0].Key = RPM_KEY_SWEN;
        kv[0].Value = 1;
        kv[1].Key = RPM_KEY_UV;
        kv[1].Value = g_UsbLdo[i].Uv;
        kv[2].Key = RPM_KEY_MA;
        kv[2].Value = USB_PHY_LOAD_MA;
        s = RpmVote(P, RPM_TYPE_LDOA, g_UsbLdo[i].Id, kv, 3);
        if (!NT_SUCCESS(s)) {
            P->UsbLdoVoted = FALSE;
        }
        T550SleepMs(2);
        (VOID)T550SpmiRead(h, PMIC_LDO_MODE, &mode);
        uv = PmicLdoUv(h, &en);
        T550Log(&P->Log, "USB: L%u %u uV, enable bit %u, mode %02x -> %02x (80 = high power), vote 0x%08x",
                g_UsbLdo[i].Id, uv, en, P->UsbLdoMode[i], mode, s);
    }
}

/* ------------------------------------------------------------------ */
/* PHY registers (UsbLock held, PASSIVE_LEVEL)                        */
/* ------------------------------------------------------------------ */

static BOOLEAN UlpiRun(PPLAT P, ULONG Command, ULONG Busy)
{
    ULONG i;

    T550Wr(&P->Usb, USB_ULPI, Command);
    for (i = 0; i < 1000; i++) {
        if ((T550Rd(&P->Usb, USB_ULPI) & Busy) == 0) {
            return TRUE;
        }
        T550DelayUs(1);
    }
    return FALSE;
}

/* 0xFFFF = no answer */
static USHORT UlpiRd(PPLAT P, UCHAR Reg)
{
    if (!UlpiRun(P, ULPI_WAKEUP, ULPI_WAKEUP) || !UlpiRun(P, ULPI_RUN | ((ULONG)Reg << 16), ULPI_RUN)) {
        return 0xFFFF;
    }
    return (USHORT)((T550Rd(&P->Usb, USB_ULPI) >> 8) & 0xFF);
}

static BOOLEAN UlpiWr(PPLAT P, UCHAR Reg, UCHAR Val)
{
    return UlpiRun(P, ULPI_WAKEUP, ULPI_WAKEUP) &&
           UlpiRun(P, ULPI_RUN | ULPI_WRITE | ((ULONG)Reg << 16) | Val, ULPI_RUN);
}

/* which setting of usbport.h does the PHY have?  -1 = none of them, or no answer */
static int UsbPhyRead(PPLAT P)
{
    USHORT v;
    int    i;

    for (i = 0; i < 4; i++) {
        v = UlpiRd(P, (UCHAR)(PHY_TUNE + i));
        if (v == 0xFFFF) {
            return -1;
        }
        P->UsbTune[i] = (UCHAR)v;
    }
    v = UlpiRd(P, PHY_MISC_A);
    if (v == 0xFFFF) {
        return -1;
    }
    P->UsbMisc = (UCHAR)v;
    for (i = 0; i < USB_NSET; i++) {
        if (RtlCompareMemory(P->UsbTune, UsbPhySetting(i)->Tune, 4) == 4) {
            return i;
        }
    }
    return -1;
}

static VOID UsbPhyTune(PPLAT P, int Set)
{
    ULONG i;

    for (i = 0; i < 4; i++) {
        (VOID)UlpiWr(P, (UCHAR)(PHY_TUNE + i), UsbPhySetting(Set)->Tune[i]);
    }
}

/*
 * Give the PHY another setting: the same steps as the firmware's ACPI code
 * (Dsdt.asl HPST: PTUN, PPOR, host terminations), which runs after every
 * controller reset.  The PHY takes the values over only at its power-on
 * reset.  Nothing is connected and the controller is stopped.
 */
static VOID UsbPhyApply(PPLAT P, int Set)
{
    ULONG ctrl, i;

    UsbPhyTune(P, Set);
    ctrl = T550Rd(&P->Usb, USB_PHY_CTRL) & ~PHY_POR;
    T550Wr(&P->Usb, USB_PHY_CTRL, ctrl | PHY_POR);
    T550DelayUs(12);
    T550Wr(&P->Usb, USB_PHY_CTRL, ctrl);
    for (i = 0; i < 20; i++) {
        T550SleepMs(1);
        if (UlpiRd(P, 0) != 0xFFFF) {
            break;
        }
    }
    if (UsbPhyRead(P) != Set) {
        UsbPhyTune(P, Set);
    }
    (VOID)UlpiWr(P, PHY_MISC_A_SET, 0x03);      /* VBUS valid from software: the pin is not connected */
    (VOID)UlpiWr(P, PHY_OTG_CTRL_SET, 0x06);    /* D+/D- pull-downs */
    (VOID)UlpiWr(P, PHY_FUNC_CTRL_CLR, 0x04);   /* no device-side pull-up */
    (VOID)UlpiWr(P, PHY_FUNC_CTRL_SET, 0x40);   /* not suspended */
    P->UsbSp.Active = UsbPhyRead(P);
    P->UsbPhyWrites++;
    if (P->UsbSp.Active != Set) {
        P->UsbPhyFails++;
        P->UsbSp.Active = -1;                   /* unknown: full speed */
    }
    T550Log(&P->Log, "USB: PHY setting %d (%s): %02x %02x %02x %02x / %02x%s", Set, UsbPhySetting(Set)->Name,
            P->UsbTune[0], P->UsbTune[1], P->UsbTune[2], P->UsbTune[3], P->UsbMisc,
            P->UsbSp.Active == Set ? "" : " - NOT TAKEN");
}

/* ------------------------------------------------------------------ */
/* port watch                                                         */
/* ------------------------------------------------------------------ */

/*
 * PORTSC is written only when UsbFsMayWrite allows it, with the
 * write-1-to-clear bits masked, so the EHCI driver's state is untouched.
 */
static VOID UsbFsApply(PPLAT P, BOOLEAN Want, ULONG Md)
{
    ULONG   sc;
    BOOLEAN wrote = FALSE;
    KIRQL   irql;

    /* read, check and write without being preempted: usbehci changes PORTSC too */
    KeAcquireSpinLock(&P->UsbScLock, &irql);
    sc = T550Rd(&P->Usb, USB_PORTSC);
    if (Want != ((sc & SC_PFSC) != 0) && UsbFsMayWrite(Md, sc)) {
        T550Wr(&P->Usb, USB_PORTSC, (sc & ~(SC_W1C | SC_PFSC)) | (Want ? SC_PFSC : 0));
        sc = T550Rd(&P->Usb, USB_PORTSC);
        wrote = TRUE;
    }
    KeReleaseSpinLock(&P->UsbScLock, irql);
    if (wrote) {
        P->UsbFsWrites++;
        if (Want != ((sc & SC_PFSC) != 0) && P->UsbFsRefused++ == 0) {
            T550Log(&P->Log, "USB: the full-speed bit did not stick (portsc %08x)", sc);
        }
    }
}

static VOID UsbRecord(PPLAT P, BOOLEAN Ok, ULONG Sc, ULONGLONG Now)
{
    USB_TRY *t = &P->UsbTry[P->UsbTries % USB_TRY_N];

    t->AtMs = (ULONG)((Now - P->Log.StartUs) / 1000);
    t->HeldMs = P->UsbSp.HeldMs;
    t->Portsc = Sc;
    t->Set = (CHAR)P->UsbSp.Active;
    t->Ok = Ok;
    t->Int = UlpiRd(P, PHY_INT_STATUS);
    t->Latch = UlpiRd(P, PHY_INT_LATCH);
    t->Line = UlpiRd(P, PHY_DEBUG);
    P->UsbTries++;
    T550Log(&P->Log, "USB: high speed %s after %u ms, PHY setting %d (int %02x latch %02x line %02x)",
            Ok ? "holds" : "lost", t->HeldMs, (int)t->Set, t->Int, t->Latch, t->Line);
}

static VOID UsbTraceStart(PPLAT P, ULONGLONG Now, ULONG Sc, ULONG Cmd)
{
    P->UsbTracing = TRUE;
    P->UsbTraceStartUs = Now;
    P->UsbTraceN = 0;
    P->UsbTraces++;
    P->UsbLastSc = ~Sc;
    P->UsbLastCmd = Cmd;
    T550WorkerSetPeriod(&P->UsbWorker, USB_TRACE_PERIOD_US);
}

/*
 * Own thread, no P->Lock: the controller stays in D0 while Windows runs
 * (DSDT _S0W 0, no _PS3), so its registers can always be read.
 */
static VOID UsbTick(PVOID Context)
{
    PPLAT      P = (PPLAT)Context;
    USB_SPEED *u = &P->UsbSp;
    ULONGLONG  now = T550NowUs();
    ULONG      cmd, sts, sc, md, failed;
    int        ev, good;
    BOOLEAN    save = FALSE;

    KeAcquireGuardedMutex(&P->UsbLock);
    cmd = T550Rd(&P->Usb, USB_USBCMD);
    sts = T550Rd(&P->Usb, USB_USBSTS);
    sc = T550Rd(&P->Usb, USB_PORTSC);
    md = T550Rd(&P->Usb, USB_USBMODE);

    u->ForceFs = (InterlockedCompareExchange(&P->UsbForceFs, 0, 0) != 0);
    if (InterlockedExchange(&P->UsbRetest, 0)) {
        UsbSpeedForget(u);
        P->UsbPhyFails = 0;
        save = TRUE;
    }
    if (!u->Started && (md & 3) == 3 && (sc & SC_PHCD) == 0) {
        u->Active = UsbPhyRead(P);
    }
    ev = UsbSpeedStep(u, sc, now);
    if (ev & USB_EV_PLUG) {
        /* Windows may have reset the controller since the last check: what does the PHY have now? */
        u->Active = (sc & SC_PHCD) ? -1 : UsbPhyRead(P);
        (VOID)UlpiRd(P, PHY_INT_LATCH);         /* start with a clean latch */
    }
    if (ev & (USB_EV_HS_LOST | USB_EV_HS_OK)) {
        UsbRecord(P, (ev & USB_EV_HS_OK) != 0, sc, now);
    }
    if (ev & USB_EV_SAVE) {
        save = TRUE;
    }

    if (u->Plugged == 0 && P->UsbPhyFails < USB_PHY_MAX_FAILS && UsbPhyMayWrite(u, cmd, md, sc, now)) {
        int next = UsbSpeedNext(u);

        if (u->Active == next && now - P->UsbPhyCheckUs >= USB_PHY_CHECK_US) {
            P->UsbPhyCheckUs = now;
            u->Active = UsbPhyRead(P);
        }
        if (u->Active != next) {
            P->UsbPhyCheckUs = now;
            UsbPhyApply(P, next);
        }
    }
    UsbFsApply(P, (BOOLEAN)(UsbSpeedWantFs(u) != 0), md);

    if (((ev & USB_EV_PLUG) || (ev & USB_EV_HS_LOST)) && !P->UsbTracing) {
        UsbTraceStart(P, now, sc, cmd);
    }
    if (P->UsbTracing) {
        if ((((sc ^ P->UsbLastSc) & ~SC_LS_MASK) != 0 || ((cmd ^ P->UsbLastCmd) & 0x3) != 0) &&
            P->UsbTraceN < USB_TRACE_N) {
            USB_TRACE_ENTRY *e = &P->UsbTrace[P->UsbTraceN];

            e->Us = (ULONG)(now - P->UsbTraceStartUs);
            e->Portsc = sc;
            e->Cmd = cmd;
            e->Sts = sts;
            P->UsbTraceN++;
        }
        P->UsbLastSc = sc;
        P->UsbLastCmd = cmd;
        if (now - P->UsbTraceStartUs >= USB_TRACE_LEN_US) {
            P->UsbTracing = FALSE;
            T550WorkerSetPeriod(&P->UsbWorker, USB_IDLE_US);
        }
    }
    failed = u->Failed;
    good = u->Good;
    KeReleaseGuardedMutex(&P->UsbLock);

    if (save) {
        PlatRegSet(L"UsbHsFailed", failed);
        PlatRegSet(L"UsbHsGood", (ULONG)(good + 1));    /* 0 = none */
        PlatRegSet(L"UsbHsTable", USB_SET_VERSION);
    }
}

/* at device add: the setting and the results of earlier plug-ins */
VOID UsbConfig(PPLAT P, ULONG FullOnly, ULONG Table, ULONG Failed, ULONG Good)
{
    KeInitializeGuardedMutex(&P->UsbLock);
    KeInitializeSpinLock(&P->UsbScLock);
    P->UsbForceFs = FullOnly ? 1 : 0;
    if (Table != USB_SET_VERSION) {
        Failed = 0;
        Good = 0;
    }
    UsbSpeedInit(&P->UsbSp, (int)P->UsbForceFs, Failed, (int)Good - 1);
}

VOID UsbWatchStart(PPLAT P)
{
    if (P->Usb.Va == NULL && !NT_SUCCESS(T550MmioMap(&P->Usb, USB_PHYS, 0x1000))) {
        RtlZeroMemory(&P->Usb, sizeof(P->Usb));
    }
    if (P->UsbClk.Va == NULL && !NT_SUCCESS(T550MmioMap(&P->UsbClk, USB_CLK_PHYS, 0x1000))) {
        RtlZeroMemory(&P->UsbClk, sizeof(P->UsbClk));
    }
    if (P->Usb.Va == NULL || P->UsbWorkerRunning) {
        return;
    }
    UsbSpeedInit(&P->UsbSp, (int)P->UsbForceFs, P->UsbSp.Failed, P->UsbSp.Good);
    P->UsbTracing = FALSE;
    P->UsbPhyCheckUs = 0;
    if (NT_SUCCESS(T550WorkerStart(&P->UsbWorker, USB_IDLE_US, FALSE, LOW_REALTIME_PRIORITY, UsbTick, P))) {
        P->UsbWorkerRunning = TRUE;
    } else {
        T550Log(&P->Log, "USB: port watch did not start");
    }
}

VOID UsbWatchStop(PPLAT P)
{
    if (P->UsbWorkerRunning) {
        T550WorkerStop(&P->UsbWorker);
        P->UsbWorkerRunning = FALSE;
    }
}

/* driver stopped or updated: release everything */
VOID UsbRelease(PPLAT P)
{
    T550SpmiClose(&P->UsbL7);
    T550SpmiClose(&P->UsbL13);
    T550MmioUnmap(&P->UsbClk);
    T550MmioUnmap(&P->Usb);
}

/* ------------------------------------------------------------------ */
/* report                                                             */
/* ------------------------------------------------------------------ */

/* port state in words: connected, enabled, reset, suspended, change bits, line state, speed */
static VOID UsbScWords(ULONG Sc, CHAR *Buf, size_t Len)
{
    static const CHAR *speed[4] = { "FS", "LS", "HS", "?" };
    static const CHAR *line[4] = { "SE0", "K", "J", "?" };

    (VOID)RtlStringCbPrintfA(Buf, Len, "%s %s%s%s%s%s line %s %s%s", (Sc & SC_CCS) ? "conn" : "----",
                             (Sc & SC_PE) ? "en" : "--", (Sc & SC_PR) ? " RESET" : "",
                             (Sc & SC_SUSP) ? " susp" : "", (Sc & SC_CSC) ? " csc" : "",
                             (Sc & SC_PEC) ? " pec" : "", line[SC_LINE(Sc)], speed[SC_SPEED(Sc)],
                             (Sc & SC_PFSC) ? " fs-only" : "");
}

/* t550info.exe shows this text up to the ";" */
static const CHAR *UsbSpeedText(const USB_SPEED *U)
{
    if (U->ForceFs) {
        return "full speed only (setting)";
    }
    if (U->Good >= 0) {
        return U->Fallback ? "automatic, link lost: 12 Mbit/s until unplugged" : "automatic, high speed works";
    }
    if (U->Failed == (1UL << USB_NSET) - 1) {
        return "automatic, high speed failed: 12 Mbit/s";
    }
    if (U->Active < 0) {
        return "automatic, PHY state unknown: 12 Mbit/s";
    }
    return "automatic, testing high speed";
}

/* P->Lock held (PMIC access) */
VOID UsbStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *speed[4] = { "full speed (12 Mbit/s)", "low speed (1.5 Mbit/s)", "high speed (480 Mbit/s)", "?" };
    static const CHAR *line[4] = { "SE0", "K", "J", "?" };
    static const CHAR *mode[4] = { "idle", "?", "device", "host" };
    USB_SPEED *u = &P->UsbSp;
    ULONG      cmd, sts, sc, md, i;
    UCHAR      m7 = 0, m13 = 0;
    CHAR       w[96];

    if (P->Usb.Va == NULL) {
        return;
    }
    cmd = T550Rd(&P->Usb, USB_USBCMD);
    sts = T550Rd(&P->Usb, USB_USBSTS);
    sc = T550Rd(&P->Usb, USB_PORTSC);
    md = T550Rd(&P->Usb, USB_USBMODE);
    if (sc & SC_CCS) {
        T550Text(T, "USB port       : device connected, %s, %s%s%s\r\n", (sc & SC_PE) ? "enabled" : "NOT enabled",
                 speed[SC_SPEED(sc)], (sc & SC_PFSC) ? ", full speed only" : "",
                 (sc & SC_SUSP) ? ", suspended" : "");
    } else {
        T550Text(T, "USB port       : nothing connected (line %s)%s\r\n", line[SC_LINE(sc)],
                 (sc & SC_PHCD) ? ", PHY in low power" : "");
    }
    T550Text(T, "USB controller : %s mode%s, %s; usbcmd %08x usbsts %08x portsc %08x usbmode %08x\r\n",
             mode[md & 3], (md & 0x10) ? " (streaming off)" : "", (cmd & 1) ? "running" : "stopped",
             cmd, sts, sc, md);
    T550Text(T, "USB vendor regs: sbuscfg %08x ahb_mode %08x genconfig %08x genconfig_2 %08x phy_ctrl %08x\r\n",
             T550Rd(&P->Usb, USB_SBUSCFG), T550Rd(&P->Usb, USB_AHBMODE), T550Rd(&P->Usb, USB_GENCONFIG),
             T550Rd(&P->Usb, USB_GENCONFIG2), T550Rd(&P->Usb, USB_PHY_CTRL));
    if (P->UsbClk.Va != NULL) {
        T550Text(T, "USB core clock : cfg %08x (113 = 80 MHz), branch %08x\r\n", T550Rd(&P->UsbClk, USB_CLK_SYS_CFG),
                 T550Rd(&P->UsbClk, USB_CLK_SYS_CBCR));
    }
    if (P->UsbL7.Open && P->UsbL13.Open) {
        (VOID)T550SpmiRead(&P->UsbL7, PMIC_LDO_MODE, &m7);
        (VOID)T550SpmiRead(&P->UsbL13, PMIC_LDO_MODE, &m13);
        T550Text(T, "USB supplies   : L7 %u mV %s power (mode %02x, before %02x), L13 %u mV %s power (mode %02x, "
                 "before %02x)%s\r\n", PmicLdoUv(&P->UsbL7, NULL) / 1000, (m7 & 0x80) ? "high" : "LOW", m7,
                 P->UsbLdoMode[0], PmicLdoUv(&P->UsbL13, NULL) / 1000, (m13 & 0x80) ? "high" : "LOW", m13,
                 P->UsbLdoMode[1], P->UsbLdoVoted ? "" : ", REQUEST FAILED");
    }

    KeAcquireGuardedMutex(&P->UsbLock);
    T550Text(T, "USB speed      : %s; port bit %s, changed %u times, refused %u%s\r\n", UsbSpeedText(u),
             (sc & SC_PFSC) ? "full speed only" : "high speed allowed", P->UsbFsWrites, P->UsbFsRefused,
             P->UsbWorkerRunning ? "" : ", PORT WATCH NOT RUNNING");
    T550Text(T, "USB PHY        : %02x %02x %02x %02x / %02x = setting %d (%s), next %d; failed mask %x, good %d, "
             "%u changes, %u failed\r\n", P->UsbTune[0], P->UsbTune[1], P->UsbTune[2], P->UsbTune[3], P->UsbMisc,
             u->Active, u->Active >= 0 ? UsbPhySetting(u->Active)->Name : "unknown", UsbSpeedNext(u), u->Failed,
             u->Good, P->UsbPhyWrites, P->UsbPhyFails);
    for (i = (P->UsbTries > USB_TRY_N) ? P->UsbTries - USB_TRY_N : 0; i < P->UsbTries; i++) {
        const USB_TRY *t = &P->UsbTry[i % USB_TRY_N];

        T550Text(T, "  try %2u at %u.%03u s: setting %d, high speed %s, seen for %u ms%s%s  (int %02x latch %02x line "
                 "%02x portsc %08x)\r\n", i + 1, t->AtMs / 1000, t->AtMs % 1000, (int)t->Set,
                 t->Ok ? "HOLDS" : "lost", t->HeldMs,
                 (!t->Ok && t->Latch != 0xFFFF && (t->Latch & PHY_INT_HOSTDISC)) ? ", PHY saw an unplug" : "",
                 (t->Int != 0xFFFF && (t->Int & PHY_INT_VBUSVALID) == 0) ? ", VBUS not valid" : "",
                 t->Int, t->Latch, t->Line, t->Portsc);
    }
    if (P->UsbTraces == 0) {
        T550Text(T, "USB trace      : nothing plugged in since Windows started\r\n");
    } else {
        T550Text(T, "USB trace      : recording %u, %u changes%s:\r\n", P->UsbTraces, P->UsbTraceN,
                 P->UsbTracing ? " (still recording)" : " in 8 s");
        for (i = 0; i < P->UsbTraceN && i < USB_TRACE_N; i++) {
            UsbScWords(P->UsbTrace[i].Portsc, w, sizeof(w));
            T550Text(T, "  +%5u ms  %s  (portsc %08x usbcmd %08x usbsts %08x)\r\n", P->UsbTrace[i].Us / 1000, w,
                     P->UsbTrace[i].Portsc, P->UsbTrace[i].Cmd, P->UsbTrace[i].Sts);
        }
    }
    KeReleaseGuardedMutex(&P->UsbLock);
}
