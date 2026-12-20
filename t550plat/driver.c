/*
 * driver.c - KMDF shell of the T550 platform driver (ACPI\T5500001).
 *
 * D0Entry: read fuses and the boot state, open the RPM channel, start the
 * governor.  D0Exit: stop the governor and put the CPU back to the boot
 * speed and voltage.  The device always starts, so t550info.exe can show
 * why scaling is off when a check fails.
 *
 * Shut down: the firmware ends Windows' shutdown by dropping PS_HOLD, and
 * the PMIC is set to "hard reset" at boot, so the tablet restarted.  When
 * Windows powers off (shut down, or hibernate for fast startup) D0Exit now
 * sets the PS_HOLD reset type to "shut down" first, with the sequence of
 * LK / the firmware's pm8x41_reset_configure.  Restart keeps "hard reset".
 *
 * Overclock crash guard: while an overclock is switched on, the value
 * Parameters\OcArmed is 1 (flushed to disk).  A real shut down or restart
 * clears it (IRP_MJ_SHUTDOWN), so finding it set at start means the last
 * session crashed or froze while overclocked: the overclock is switched off
 * and t550info says why.  Fast startup (hibernate) keeps the session, so
 * the mark stays.
 *
 * USB: a worker watches the port.  With "full speed only" (default on) it
 * sets PORTSC.PFSC while nothing is plugged in, so the next device connects
 * without the high-speed handshake; and it records how the port changes
 * for 8 s after every plug-in (shown in the report).
 */
#include "plat.h"

#define PMIC_PON_BASE           0x000800    /* PM8916 SID 0, PON */
#define PON_PS_HOLD_RESET_CTL   0x5A        /* [3:0] reset type */
#define PON_PS_HOLD_RESET_CTL2  0x5B        /* bit 7: S2_RESET_EN */
#define   PON_S2_RESET_EN       0x80
#define PON_TYPE_SHUTDOWN       0x04
#define PON_TYPE_HARD_RESET     0x07

#define USB_PHYS                0x078D9000ULL

/* ChipIdea registers (non-LPM layout of the MSM8916 core) */
#define USB_SBUSCFG             0x090
#define USB_AHBMODE             0x098
#define USB_GENCONFIG           0x09C
#define USB_GENCONFIG2          0x0A0
#define USB_USBCMD              0x140
#define USB_USBSTS              0x144
#define USB_PORTSC              0x184
#define USB_USBMODE             0x1A8
#define   SC_CCS                0x00000001
#define   SC_CSC                0x00000002      /* write 1 to clear */
#define   SC_PE                 0x00000004
#define   SC_PEC                0x00000008      /* write 1 to clear */
#define   SC_OCC                0x00000020      /* write 1 to clear */
#define   SC_SUSP               0x00000080
#define   SC_PR                 0x00000100
#define   SC_LS_MASK            0x00000C00
#define   SC_PHCD               0x00800000
#define   SC_PFSC               0x01000000      /* force full speed: no chirp */
#define   SC_W1C                (SC_CSC | SC_PEC | SC_OCC)
#define USB_IDLE_US             100000          /* watch for a plug-in */
#define USB_TRACE_PERIOD_US     4000            /* while tracing (rounded up to the system tick) */
#define USB_TRACE_LEN_US        8000000

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD PlatDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY PlatD0Entry;
static EVT_WDF_DEVICE_D0_EXIT PlatD0Exit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PlatIoctl;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP PlatCleanup;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS PlatShutdownIrp;

static BOOLEAN g_Disabled;

static ULONG RegDword(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG          v = 0;

    if (Key == NULL) {
        return Default;
    }
    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

static VOID RegSetDword(WDFDRIVER Driver, PCWSTR Name, ULONG Value)
{
    WDFKEY         key;
    UNICODE_STRING n;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&n, Name);
        (VOID)WdfRegistryAssignULong(key, &n, Value);
        WdfRegistryClose(key);
    }
}

/* the same, flushed to disk: the crash guard must survive a crash right after */
static VOID RegSetDwordFlush(WDFDRIVER Driver, PCWSTR Name, ULONG Value)
{
    WDFKEY         key;
    UNICODE_STRING n;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&n, Name);
        if (NT_SUCCESS(WdfRegistryAssignULong(key, &n, Value))) {
            (VOID)ZwFlushKey(WdfRegistryWdmGetHandle(key));
        }
        WdfRegistryClose(key);
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, PlatDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static NTSTATUS PlatDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key = NULL;
    PPLAT                        P;
    NTSTATUS                     s;

    ULONG                        ocKhz = 0, ocUv = OC_DEFAULT_UV, armed = 0, fixedKhz = 800000, usbFs = 1;
    ULONG                        crashOff = 0;
    WDF_OBJECT_ATTRIBUTES        qattr;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = PlatD0Entry;
    pnp.EvtDeviceD0Exit = PlatD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);
    /* IRP_MJ_SHUTDOWN (IoRegisterShutdownNotification below): clears the overclock crash guard */
    s = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, PlatShutdownIrp, IRP_MJ_SHUTDOWN, NULL, 0);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, PLAT);
    attr.EvtCleanupCallback = PlatCleanup;
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    P = PlatGet(dev);
    RtlZeroMemory(P, sizeof(*P));
    P->Device = dev;
    KeInitializeGuardedMutex(&P->Lock);
    KeInitializeGuardedMutex(&P->UsbLock);
    T550LogInit(&P->Log);
    P->WinMode = WINMODE_UNKNOWN;
    P->SaverOn = -1;
    P->PlanKind = -1;
    P->ProcMaxPct = -1;
    P->ProcMinPct = -1;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        g_Disabled = (RegDword(key, L"Disable", 0) != 0);
        P->CfgMaxKhz = RegDword(key, L"MaxKhz", 0);
        P->CfgMinKhz = RegDword(key, L"MinKhz", 400000);
        P->CfgDisableTurbo = RegDword(key, L"DisableTurbo", 0);
        P->Mode = (LONG)RegDword(key, L"Mode", T550_PLAT_MODE_AUTO);
        P->UserMaxKhz = (LONG)RegDword(key, L"UserMaxKhz", 0);
        fixedKhz = RegDword(key, L"FixedKhz", 800000);
        ocKhz = RegDword(key, L"OcMaxKhz", 0);
        ocUv = RegDword(key, L"OcUv", OC_DEFAULT_UV);
        armed = RegDword(key, L"OcArmed", 0);
        crashOff = RegDword(key, L"OcCrashOff", 0);
        usbFs = RegDword(key, L"UsbForceFs", 1);
        WdfRegistryClose(key);
    } else {
        P->CfgMinKhz = 400000;
    }
    if ((ULONG)P->Mode > T550_PLAT_MODE_FIXED) {
        P->Mode = T550_PLAT_MODE_AUTO;
    }
    P->FixedKhz = (LONG)((fixedKhz >= 200000 && fixedKhz <= T550_OC_MAX_KHZ) ? fixedKhz : 800000);
    P->OcUv = (LONG)((ocUv >= T550_OC_MIN_UV && ocUv <= T550_OC_MAX_UV) ? ocUv : OC_DEFAULT_UV);
    P->UsbForceFs = usbFs ? 1 : 0;
    if (ocKhz != 0 && (ocKhz < T550_OC_MIN_KHZ || ocKhz > T550_OC_MAX_KHZ)) {
        ocKhz = 0;
    }
    P->OcCrashOff = (crashOff != 0);
    if (ocKhz != 0 && armed != 0) {
        /* the last session ended without a shut down or restart while overclocked */
        RegSetDword(Driver, L"OcMaxKhz", 0);
        RegSetDword(Driver, L"OcCrashOff", 1);
        RegSetDwordFlush(Driver, L"OcArmed", 0);
        P->OcCrashOff = TRUE;
        T550Log(&P->Log, "overclock switched off: Windows did not shut down properly while overclocked");
    } else if (ocKhz != 0) {
        RegSetDwordFlush(Driver, L"OcArmed", 1);    /* on disk before the first overclocked cycle */
        P->OcKhz = (LONG)ocKhz;
        P->OcOn = 1;
        T550Log(&P->Log, "overclock on: up to %u kHz at %u uV (from 30 s after start)", ocKhz, (ULONG)P->OcUv);
    } else if (armed != 0) {
        RegSetDwordFlush(Driver, L"OcArmed", 0);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_PLAT, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    if (NT_SUCCESS(IoRegisterShutdownNotification(WdfDeviceWdmGetDeviceObject(dev)))) {
        P->ShutdownRegistered = TRUE;
    }
    PowerSettingsRegister(P);       /* battery saver, power plan, processor state */

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = PlatIoctl;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattr);
    qattr.ExecutionLevel = WdfExecutionLevelPassive;   /* registry writes in PlatIoctl */
    return WdfIoQueueCreate(dev, &qcfg, &qattr, WDF_NO_HANDLE);
}

/* device removed (driver update, uninstall, disable): no crash, so no crash guard */
static VOID PlatCleanup(WDFOBJECT Object)
{
    PPLAT P = PlatGet((WDFDEVICE)Object);

    PowerSettingsUnregister(P);
    if (P->ShutdownRegistered) {
        IoUnregisterShutdownNotification(WdfDeviceWdmGetDeviceObject((WDFDEVICE)Object));
        P->ShutdownRegistered = FALSE;
    }
    if (InterlockedCompareExchange(&P->OcOn, 0, 0)) {
        RegSetDwordFlush(WdfGetDriver(), L"OcArmed", 0);
    }
}

/* Windows shuts down or restarts: the session ended properly */
static NTSTATUS PlatShutdownIrp(WDFDEVICE Device, PIRP Irp)
{
    PPLAT P = PlatGet(Device);

    if (InterlockedCompareExchange(&P->OcOn, 0, 0)) {
        RegSetDwordFlush(WdfGetDriver(), L"OcArmed", 0);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

/* PS_HOLD reset type, as pm8x41_reset_configure (LK and the T550 firmware) */
static NTSTATUS PonSetResetType(PPLAT P, UCHAR Type)
{
    NTSTATUS s, s2;
    UCHAR    rb = 0;

    if (!P->Pon.Open) {
        return STATUS_DEVICE_NOT_READY;
    }
    s = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL2, 0x00);      /* disable PS_HOLD reset */
    KeStallExecutionProcessor(300);                                 /* "delay needed for disable to kick in" */
    if (NT_SUCCESS(s)) {
        s = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL, Type);
    }
    s2 = T550SpmiWrite(&P->Pon, PON_PS_HOLD_RESET_CTL2, PON_S2_RESET_EN);  /* always enable again */
    if (NT_SUCCESS(s)) {
        s = s2;
    }
    if (NT_SUCCESS(s)) {
        ULONG i;

        /* read back; t550keys reads the PON block too, so allow a retry */
        for (i = 0; i < 3; i++) {
            s = T550SpmiRead(&P->Pon, PON_PS_HOLD_RESET_CTL, &rb);
            if (NT_SUCCESS(s) && (rb & 0x0F) == Type) {
                break;
            }
            if (NT_SUCCESS(s)) {
                s = STATUS_DEVICE_DATA_ERROR;
            }
            KeStallExecutionProcessor(50);
        }
    }
    return s;
}

static const CHAR *PonTypeName(UCHAR Type)
{
    switch (Type & 0x0F) {
    case 0x01: return "warm reset";
    case PON_TYPE_SHUTDOWN: return "power off";
    case PON_TYPE_HARD_RESET: return "restart (hard reset)";
    default: return "other";
    }
}

/* port state in words: connected, enabled, reset, suspended, change bits, line state, speed */
static VOID UsbScWords(ULONG Sc, CHAR *Buf, size_t Len)
{
    static const CHAR *speed[4] = { "FS", "LS", "HS", "?" };
    static const CHAR *line[4] = { "SE0", "K", "J", "?" };

    (VOID)RtlStringCbPrintfA(Buf, Len, "%s %s%s%s%s%s line %s %s%s", (Sc & SC_CCS) ? "conn" : "----",
                             (Sc & SC_PE) ? "en" : "--", (Sc & SC_PR) ? " RESET" : "",
                             (Sc & SC_SUSP) ? " susp" : "", (Sc & SC_CSC) ? " csc" : "",
                             (Sc & SC_PEC) ? " pec" : "", line[(Sc >> 10) & 3], speed[(Sc >> 26) & 3],
                             (Sc & SC_PFSC) ? " fs-only" : "");
}

static VOID UsbStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *speed[4] = { "full speed (12 Mbit/s)", "low speed (1.5 Mbit/s)", "high speed (480 Mbit/s)", "?" };
    static const CHAR *line[4] = { "SE0", "K", "J", "?" };
    static const CHAR *mode[4] = { "idle", "?", "device", "host" };
    ULONG cmd, sts, sc, md, i;
    CHAR  w[96];

    if (P->Usb.Va == NULL) {
        return;
    }
    cmd = T550Rd(&P->Usb, USB_USBCMD);
    sts = T550Rd(&P->Usb, USB_USBSTS);
    sc = T550Rd(&P->Usb, USB_PORTSC);
    md = T550Rd(&P->Usb, USB_USBMODE);
    if (sc & SC_CCS) {
        T550Text(T, "USB port       : device connected, %s, %s%s%s\r\n", (sc & SC_PE) ? "enabled" : "NOT enabled",
                 speed[(sc >> 26) & 3], (sc & SC_PFSC) ? ", full speed only" : "",
                 (sc & SC_SUSP) ? ", suspended" : "");
    } else {
        T550Text(T, "USB port       : nothing connected (line %s)%s\r\n", line[(sc >> 10) & 3],
                 (sc & SC_PHCD) ? ", PHY in low power" : "");
    }
    T550Text(T, "USB controller : %s mode%s, %s; usbcmd %08x usbsts %08x portsc %08x usbmode %08x\r\n",
             mode[md & 3], (md & 0x10) ? " (streaming off)" : "", (cmd & 1) ? "running" : "stopped",
             cmd, sts, sc, md);
    T550Text(T, "USB vendor regs: sbuscfg %08x ahb_mode %08x genconfig %08x genconfig_2 %08x\r\n",
             T550Rd(&P->Usb, USB_SBUSCFG), T550Rd(&P->Usb, USB_AHBMODE), T550Rd(&P->Usb, USB_GENCONFIG),
             T550Rd(&P->Usb, USB_GENCONFIG2));
    T550Text(T, "USB full speed : %s (port bit %s, set %u times)%s\r\n",
             InterlockedCompareExchange(&P->UsbForceFs, 0, 0) ? "on - devices connect without the high-speed handshake"
                                                              : "off - high speed allowed",
             (sc & SC_PFSC) ? "set" : "clear", P->UsbFsWrites,
             P->UsbWorkerRunning ? "" : ", PORT WATCH NOT RUNNING");

    KeAcquireGuardedMutex(&P->UsbLock);
    if (P->UsbTraces == 0) {
        T550Text(T, "USB trace      : nothing plugged in since Windows started\r\n");
    } else {
        T550Text(T, "USB trace      : plug-in %u, %u changes%s:\r\n", P->UsbTraces, P->UsbTraceN,
                 P->UsbTracing ? " (still recording)" : " in 8 s");
        for (i = 0; i < P->UsbTraceN && i < USB_TRACE_N; i++) {
            UsbScWords(P->UsbTrace[i].Portsc, w, sizeof(w));
            T550Text(T, "  +%5u ms  %s  (portsc %08x usbcmd %08x usbsts %08x)\r\n", P->UsbTrace[i].Us / 1000, w,
                     P->UsbTrace[i].Portsc, P->UsbTrace[i].Cmd, P->UsbTrace[i].Sts);
        }
    }
    KeReleaseGuardedMutex(&P->UsbLock);
}

/*
 * USB port watch (own thread, no P->Lock): the controller stays in D0 while
 * Windows runs (DSDT _S0W 0, no _PS3), so its registers can always be read.
 * PORTSC is written only while nothing is connected and no reset runs, with
 * the write-1-to-clear bits masked, so the EHCI driver's state is untouched.
 */
static VOID UsbTick(PVOID Context)
{
    PPLAT     P = (PPLAT)Context;
    ULONGLONG now = T550NowUs();
    ULONG     cmd, sts, sc, md;

    cmd = T550Rd(&P->Usb, USB_USBCMD);
    sts = T550Rd(&P->Usb, USB_USBSTS);
    sc = T550Rd(&P->Usb, USB_PORTSC);
    md = T550Rd(&P->Usb, USB_USBMODE);

    if ((md & 3) == 3 && (cmd & 1) && !(sc & (SC_CCS | SC_PR))) {
        BOOLEAN want = (InterlockedCompareExchange(&P->UsbForceFs, 0, 0) != 0);

        if (want != ((sc & SC_PFSC) != 0)) {
            T550Wr(&P->Usb, USB_PORTSC, (sc & ~(SC_W1C | SC_PFSC)) | (want ? SC_PFSC : 0));
            sc = T550Rd(&P->Usb, USB_PORTSC);
            P->UsbFsWrites++;
        }
    }

    KeAcquireGuardedMutex(&P->UsbLock);
    if ((sc & SC_CCS) && !P->UsbPrevCcs && !P->UsbTracing) {
        /* plugged in: record every change for 8 s */
        P->UsbTracing = TRUE;
        P->UsbTraceStartUs = now;
        P->UsbTraceN = 0;
        P->UsbTraces++;
        P->UsbLastSc = ~sc;
        P->UsbLastCmd = cmd;
        T550WorkerSetPeriod(&P->UsbWorker, USB_TRACE_PERIOD_US);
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
    P->UsbPrevCcs = sc & SC_CCS;
    KeReleaseGuardedMutex(&P->UsbLock);
}

static VOID UsbWatchStart(PPLAT P)
{
    if (P->Usb.Va == NULL || P->UsbWorkerRunning) {
        return;
    }
    P->UsbPrevCcs = T550Rd(&P->Usb, USB_PORTSC) & SC_CCS;     /* a device already there is not traced */
    P->UsbTracing = FALSE;
    if (NT_SUCCESS(T550WorkerStart(&P->UsbWorker, USB_IDLE_US, FALSE, LOW_REALTIME_PRIORITY, UsbTick, P))) {
        P->UsbWorkerRunning = TRUE;
    } else {
        T550Log(&P->Log, "USB: port watch did not start");
    }
}

static VOID UsbWatchStop(PPLAT P)
{
    if (P->UsbWorkerRunning) {
        T550WorkerStop(&P->UsbWorker);
        P->UsbWorkerRunning = FALSE;
    }
}

/*
 * PM8916 L17 = 2.85 V supply of the accelerometer (stock DT: 8916_l17,
 * 2850000..3100000 uV, init 2850000).  Only this driver talks to the RPM,
 * so it switches the sensor rail on for t550accel.
 */
static VOID SensorRails(PPLAT P)
{
    RPM_KVP  kv[2];
    NTSTATUS s;

    kv[0].Key = RPM_KEY_SWEN;
    kv[0].Value = 1;
    kv[1].Key = RPM_KEY_UV;
    kv[1].Value = 2850000;
    s = RpmVote(P, RPM_TYPE_LDOA, 17, kv, 2);
    P->SensorRailOk = NT_SUCCESS(s);
    T550Log(&P->Log, "sensor rail L17 2.85 V on: 0x%08x", s);
}

static NTSTATUS PlatD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PPLAT    P = PlatGet(Device);
    NTSTATUS s;

    UNREFERENCED_PARAMETER(PreviousState);
    if (g_Disabled) {
        T550Log(&P->Log, "disabled in the registry (Parameters\\Disable)");
        return STATUS_SUCCESS;
    }

    KeAcquireGuardedMutex(&P->Lock);
    if (!P->Pon.Open && !NT_SUCCESS(T550SpmiOpen(&P->Pon, PMIC_PON_BASE))) {
        T550Log(&P->Log, "PON: no SPMI channel - shutting down will restart the tablet");
    }
    if (P->PonShutdown) {
        /* back from a power-off that did not happen (e.g. hibernate cancelled) */
        if (NT_SUCCESS(PonSetResetType(P, PON_TYPE_HARD_RESET))) {
            P->PonShutdown = FALSE;
        }
    }
    if (P->Usb.Va == NULL && !NT_SUCCESS(T550MmioMap(&P->Usb, USB_PHYS, 0x1000))) {
        RtlZeroMemory(&P->Usb, sizeof(P->Usb));
    }
    P->OcFromUs = T550NowUs() + OC_START_DELAY_US;     /* overclock speeds only 30 s after start */
    s = DvfsInit(P);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "init: 0x%08x - CPU speed stays as it is", s);
    }
    (VOID)TsensInit(P);
    /* the RPM doorbell lives in the APCS block mapped by DvfsInit */
    if (P->Apcs.Va != NULL && NT_SUCCESS(RpmOpen(P))) {
        SensorRails(P);
        if (P->HwOk && P->VoltOk && !P->CfgDisableTurbo) {
            DvfsInitVotes(P);
        }
    }
    KeReleaseGuardedMutex(&P->Lock);

    if (P->HwOk) {
        s = GovStart(P);
        if (!NT_SUCCESS(s)) {
            T550Log(&P->Log, "governor start failed 0x%08x", s);
        }
    }
    UsbWatchStart(P);
    return STATUS_SUCCESS;
}

static NTSTATUS PlatD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PPLAT        P = PlatGet(Device);
    POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

    UNREFERENCED_PARAMETER(TargetState);
    UsbWatchStop(P);
    GovStop(P);
    KeAcquireGuardedMutex(&P->Lock);
    DvfsRestoreBoot(P);
    RpmClose(P);
    TsensDeinit(P);
    DvfsDeinit(P);
    P->HwOk = FALSE;
    if (!g_Disabled && P->Pon.Open) {
        if (action == PowerActionShutdown || action == PowerActionShutdownOff ||
            action == PowerActionHibernate) {
            /* Windows powers off next (fast startup = hibernate, then off) */
            P->PonShutdown = NT_SUCCESS(PonSetResetType(P, PON_TYPE_SHUTDOWN));
        } else if (action == PowerActionShutdownReset) {
            (VOID)PonSetResetType(P, PON_TYPE_HARD_RESET);
            P->PonShutdown = FALSE;
        }
    }
    if (action == PowerActionNone) {
        /* driver stopped or updated: release everything */
        T550SpmiClose(&P->Pon);
        T550MmioUnmap(&P->Usb);
    }
    KeReleaseGuardedMutex(&P->Lock);
    return STATUS_SUCCESS;
}

static VOID PlatIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PPLAT    P = PlatGet(WdfIoQueueGetDevice(Queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    size_t   info = 0;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);

    if (Code == IOCTL_T550_GET_STATUS) {
        CHAR     *buf;
        size_t    len;
        T550_TEXT t;

        s = WdfRequestRetrieveOutputBuffer(Request, 256, (PVOID *)&buf, &len);
        if (NT_SUCCESS(s)) {
            T550TextInit(&t, buf, len);
            T550Text(&t, "T550 CPU speed driver 1.1 (overclock, power modes, USB watch)\r\n");
            if (g_Disabled) {
                T550Text(&t, "DISABLED in the registry.\r\n");
            }
            KeAcquireGuardedMutex(&P->Lock);
            if (P->Apcs.Va != NULL) {
                DvfsStatus(P, &t);
                GovStatus(P, &t);
                TsensStatus(P, &t);
            } else {
                T550Text(&t, "Hardware not mapped.\r\n");
            }
            if (P->Pon.Open) {
                UCHAR rt = 0;

                if (NT_SUCCESS(T550SpmiRead(&P->Pon, PON_PS_HOLD_RESET_CTL, &rt))) {
                    T550Text(&t, "Shut down      : PMIC end-of-power action now: %s (switched to power off when "
                             "Windows shuts down)\r\n", PonTypeName(rt));
                }
            }
            UsbStatus(P, &t);
            KeReleaseGuardedMutex(&P->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&P->Log, t.Buf + t.Used, t.Size - t.Used);
            info = t.Used + 1;
            if (info > len) {
                info = len;
            }
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;
        WDFDRIVER       drv = WdfGetDriver();

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(T550_SET_VALUE), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            switch (in->Key) {
            case T550_KEY_PLAT_MODE:
                if (in->Value < T550_PLAT_MODE_AUTO || in->Value > T550_PLAT_MODE_FIXED) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->Mode, in->Value);
                RegSetDword(drv, L"Mode", (ULONG)in->Value);
                T550Log(&P->Log, "mode set to %d", in->Value);
                break;
            case T550_KEY_PLAT_MAXKHZ:
                if (in->Value < 0 || (in->Value != 0 && in->Value < 200000)) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->UserMaxKhz, in->Value);
                RegSetDword(drv, L"UserMaxKhz", (ULONG)in->Value);
                T550Log(&P->Log, "user cap set to %d kHz", in->Value);
                break;
            case T550_KEY_PLAT_OC_KHZ:
                if (in->Value != 0 && (in->Value < T550_OC_MIN_KHZ || in->Value > T550_OC_MAX_KHZ)) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                if (in->Value != 0) {
                    /* crash guard on disk first, then the overclock */
                    RegSetDwordFlush(drv, L"OcArmed", 1);
                    RegSetDword(drv, L"OcCrashOff", 0);
                    P->OcCrashOff = FALSE;
                    InterlockedExchange(&P->OcKhz, in->Value);
                    InterlockedExchange(&P->OcOn, 1);
                } else {
                    InterlockedExchange(&P->OcOn, 0);
                    InterlockedExchange(&P->OcKhz, 0);
                    RegSetDwordFlush(drv, L"OcArmed", 0);
                }
                RegSetDword(drv, L"OcMaxKhz", (ULONG)in->Value);
                if (in->Value != 0) {
                    RegSetDword(drv, L"OcLastKhz", (ULONG)in->Value);  /* t550info's slider while off */
                }
                T550Log(&P->Log, "overclock %s %d kHz", in->Value ? "on, up to" : "off", in->Value);
                break;
            case T550_KEY_PLAT_OC_UV:
                if (in->Value < T550_OC_MIN_UV || in->Value > T550_OC_MAX_UV) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->OcUv, in->Value);
                RegSetDword(drv, L"OcUv", (ULONG)in->Value);
                T550Log(&P->Log, "overclock voltage set to %d uV", in->Value);
                break;
            case T550_KEY_PLAT_FIXED_KHZ:
                if (in->Value < 200000 || in->Value > T550_OC_MAX_KHZ) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->FixedKhz, in->Value);
                RegSetDword(drv, L"FixedKhz", (ULONG)in->Value);
                T550Log(&P->Log, "fixed speed set to %d kHz", in->Value);
                break;
            case T550_KEY_PLAT_WINMODE:
                if (in->Value < WINMODE_UNKNOWN || in->Value > WINMODE_MIXED_REALITY) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                if (InterlockedExchange(&P->WinMode, in->Value) != in->Value) {
                    T550Log(&P->Log, "Windows power mode %d", in->Value);
                }
                break;
            case T550_KEY_PLAT_USB_FORCEFS:
                if (in->Value < 0 || in->Value > 1) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                InterlockedExchange(&P->UsbForceFs, in->Value);
                RegSetDword(drv, L"UsbForceFs", (ULONG)in->Value);
                T550Log(&P->Log, "USB full speed only %s (from the next plug-in)", in->Value ? "on" : "off");
                break;
            default:
                s = STATUS_INVALID_PARAMETER;
                break;
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
