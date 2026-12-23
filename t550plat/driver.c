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
 * USB (PHY supplies, high or full speed, port trace): usb.c.
 */
#include "plat.h"

#define PMIC_PON_BASE           0x000800    /* PM8916 SID 0, PON */
#define PON_PS_HOLD_RESET_CTL   0x5A        /* [3:0] reset type */
#define PON_PS_HOLD_RESET_CTL2  0x5B        /* bit 7: S2_RESET_EN */
#define   PON_S2_RESET_EN       0x80
#define PON_TYPE_SHUTDOWN       0x04
#define PON_TYPE_HARD_RESET     0x07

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

VOID PlatRegSet(PCWSTR Name, ULONG Value)
{
    RegSetDword(WdfGetDriver(), Name, Value);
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

VOID PlatRegSetFlush(PCWSTR Name, ULONG Value)
{
    RegSetDwordFlush(WdfGetDriver(), Name, Value);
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

    ULONG                        memFast = 1, memArmed = 0, memCrash = 0;
    ULONG                        ocKhz = 0, ocUv = OC_DEFAULT_UV, armed = 0, fixedKhz = 800000;
    ULONG                        crashOff = 0, usbFull = 0, usbTable = 0, usbFailed = 0, usbGood = 0;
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
    KeInitializeGuardedMutex(&P->GpuLock);
    T550LogInit(&P->Log);
    GpuReserve(P);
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
        memFast = RegDword(key, L"MemFast", 1);
        memArmed = RegDword(key, L"MemArmed", 0);
        memCrash = RegDword(key, L"MemCrashOff", 0);
        P->MemKhz = RegDword(key, L"MemKhz", 0);
        usbFull = RegDword(key, L"UsbFullOnly", 0);     /* up to 1.0.9: UsbForceFs, default on */
        usbTable = RegDword(key, L"UsbHsTable", 0);
        usbFailed = RegDword(key, L"UsbHsFailed", 0);
        usbGood = RegDword(key, L"UsbHsGood", 0);
        P->GpuLastStep = RegDword(key, L"GpuStep", 0);
        WdfRegistryClose(key);
    } else {
        P->CfgMinKhz = 400000;
    }
    if ((ULONG)P->Mode > T550_PLAT_MODE_FIXED) {
        P->Mode = T550_PLAT_MODE_AUTO;
    }
    P->FixedKhz = (LONG)((fixedKhz >= 200000 && fixedKhz <= T550_OC_MAX_KHZ) ? fixedKhz : 800000);
    P->OcUv = (LONG)((ocUv >= T550_OC_MIN_UV && ocUv <= T550_OC_MAX_UV) ? ocUv : OC_DEFAULT_UV);
    UsbConfig(P, usbFull, usbTable, usbFailed, usbGood);
    if (ocKhz != 0 && (ocKhz < T550_OC_MIN_KHZ || ocKhz > T550_OC_MAX_KHZ)) {
        ocKhz = 0;
    }
    P->OcCrashOff = (crashOff != 0);
    if (P->MemKhz != 200000 && P->MemKhz != 400000) {
        P->MemKhz = 0;
    }
    MemInit(P, memFast, memArmed, memCrash);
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
    GpuRelease(P);
    MemClose(P);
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

    MemClose(P);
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

/* t550disp asks for the voltage for 400 MHz or gives it back (t550ioctl.h); PASSIVE_LEVEL */
static CALLBACK_FUNCTION GpuSpeedAnswer;
static VOID GpuSpeedAnswer(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    PPLAT           P = Context;
    T550_GPU_SPEED *m = Argument1;
    NTSTATUS        s = STATUS_NOT_SUPPORTED;
    LONG            t = -1000;
    ULONG           i;

    UNREFERENCED_PARAMETER(Argument2);
    if (P == NULL || m == NULL || m->Size != sizeof(*m) || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    KeAcquireGuardedMutex(&P->GpuLock);
    KeAcquireGuardedMutex(&P->Lock);
    for (i = 0; i < TSENS_N; i++) {
        if (P->Tsens.Valid[i] && P->Tsens.DegC[i] > t) {
            t = P->Tsens.DegC[i];
        }
    }
    P->GpuDegC = m->DegC = t;
    P->GpuAsked++;
    m->Ok = 0;
    if (m->Want == 0) {
        if (P->GpuDrop != NULL) {
            P->GpuDrop = NULL;
            if (P->Rpm.Ready && P->CxFloor != 0) {
                (VOID)DvfsVoteCx(P, P->CxFloor);
            }
        }
    } else if (!P->GpuStopping && P->Rpm.Ready && P->VoltOk && P->CxFloor != 0 && P->MemState == MEM_FAST &&
               t > -1000 && t < (P->GpuDrop != NULL ? 80 : 72)) {
        if (P->GpuDrop != NULL) {
            s = STATUS_SUCCESS;
        } else {
            ULONG before = PmicSmpsUv(&P->S1, NULL);

            s = DvfsVoteCx(P, RPM_CORNER_SUPER_TURBO);
            if (NT_SUCCESS(s)) {
                KeStallExecutionProcessor(200);
                if (PmicSmpsUv(&P->S1, NULL) < before) {
                    (VOID)DvfsVoteCx(P, P->CxFloor);
                    s = STATUS_UNSUCCESSFUL;
                }
            }
            T550Log(&P->Log, "GPU 400 MHz: CX %u -> %u uV, %d C, 0x%08x", before, PmicSmpsUv(&P->S1, NULL), t, s);
        }
        if (NT_SUCCESS(s)) {
            P->GpuDrop = m->Drop;
            P->GpuContext = m->Context;
            m->Ok = 1;
        }
    }
    KeReleaseGuardedMutex(&P->Lock);
    KeReleaseGuardedMutex(&P->GpuLock);
}

static VOID GpuSpeedStart(PPLAT P)
{
    UNICODE_STRING    name = RTL_CONSTANT_STRING(T550_GPU_SPEED_CALLBACK);
    OBJECT_ATTRIBUTES oa;
    PCALLBACK_OBJECT  cb;

    if (P->GpuCallback != NULL) {
        return;
    }
    /* permanent: without that the name is gone as soon as ExCreateCallback returns, and t550disp never finds it (1.0.48) */
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&cb, &oa, TRUE, TRUE))) {
        return;
    }
    P->GpuStopping = FALSE;
    P->GpuReg = ExRegisterCallback(cb, GpuSpeedAnswer, P);
    if (P->GpuReg == NULL) {
        ObDereferenceObject(cb);
        return;
    }
    P->GpuCallback = cb;
}

/*
 * The clock goes down before the voltage may.  First that, with the lock: t550disp, which takes the same lock when it
 * stops, is still there then.
 */
static VOID GpuSpeedStop(PPLAT P)
{
    KeAcquireGuardedMutex(&P->GpuLock);
    P->GpuStopping = TRUE;
    if (P->GpuDrop != NULL) {
        P->GpuDrop(P->GpuContext);
        P->GpuDrop = NULL;
    }
    KeReleaseGuardedMutex(&P->GpuLock);
    if (P->GpuCallback != NULL) {
        ExUnregisterCallback(P->GpuReg);        /* waits for a call that is running */
        ObDereferenceObject(P->GpuCallback);
        P->GpuCallback = P->GpuReg = NULL;
    }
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
    MemStart(P);
    P->OcFromUs = T550NowUs() + OC_START_DELAY_US;     /* overclock speeds only 30 s after start */
    s = DvfsInit(P);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "init: 0x%08x - CPU speed stays as it is", s);
    }
    (VOID)TsensInit(P);
    /* the RPM doorbell lives in the APCS block mapped by DvfsInit */
    if (P->Apcs.Va != NULL && NT_SUCCESS(RpmOpen(P))) {
        SensorRails(P);
        UsbRails(P);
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
    GpuSpeedStart(P);
    return STATUS_SUCCESS;
}

static NTSTATUS PlatD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PPLAT        P = PlatGet(Device);
    POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

    UNREFERENCED_PARAMETER(TargetState);
    GpuSpeedStop(P);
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
        T550SpmiClose(&P->Rtc);
        UsbRelease(P);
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
            T550Text(&t, "T550 CPU speed driver 1.4 (overclock, power modes, USB speed, GPU test)\r\n");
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
            MemStatus(P, &t);
            MiscStatus(P, &t);
            UsbStatus(P, &t);
            GpuStatus(P, &t);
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
                RegSetDword(drv, L"UsbFullOnly", (ULONG)in->Value);
                if (in->Value == 0) {
                    InterlockedExchange(&P->UsbRetest, 1);      /* test high speed again from the start */
                }
                T550Log(&P->Log, "USB: %s (from the next plug-in)",
                        in->Value ? "full speed only" : "high speed is tested again");
                break;
            case T550_KEY_PLAT_MEMFAST:
                if (in->Value < 0 || in->Value > 1) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                MemSet(P, in->Value != 0);
                T550Log(&P->Log, "fast memory switched %s", in->Value ? "on" : "off (from the next start on)");
                break;
            case T550_KEY_PLAT_MEMKHZ:
                if (in->Value != 0 && in->Value != 200000 && in->Value != 400000) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                MemSetKhz(P, (ULONG)in->Value);
                T550Log(&P->Log, "memory speed set to %d kHz (0 = highest)", in->Value);
                break;
            case T550_KEY_PLAT_GPUTEST:
                if (in->Value != 1 || g_Disabled) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                GpuTest(P, NULL, NULL);
                break;
            default:
                s = STATUS_INVALID_PARAMETER;
                break;
            }
        }
    } else if (Code == IOCTL_T550_GPU_RUN) {
        T550_GPU_FW *fw;
        size_t       len;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(T550_GPU_FW) + T550_GPU_PM4_BYTES + T550_GPU_PFP_BYTES,
                                          (PVOID *)&fw, &len);
        if (NT_SUCCESS(s)) {
            const UCHAR *pm4 = (const UCHAR *)(fw + 1), *pfp = pm4 + T550_GPU_PM4_BYTES;

            if (g_Disabled || len != sizeof(*fw) + T550_GPU_PM4_BYTES + T550_GPU_PFP_BYTES ||
                fw->Magic != T550_GPU_FW_MAGIC || fw->Pm4Bytes != T550_GPU_PM4_BYTES ||
                fw->PfpBytes != T550_GPU_PFP_BYTES || GpuCrc32(pm4, T550_GPU_PM4_BYTES) != T550_GPU_PM4_CRC ||
                GpuCrc32(pfp, T550_GPU_PFP_BYTES) != T550_GPU_PFP_CRC) {
                s = STATUS_INVALID_PARAMETER;
            } else {
                GpuTest(P, (const ULONG *)pm4, (const ULONG *)pfp);
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
