/*
 * t550pep.c - SM-T550 processor power plug-in (PEP), report only.
 *
 * Windows' processor driver (fxppm.sys) asks a "platform extension plug-in"
 * how fast the cores run.  This one answers with the real clock, so that Task
 * Manager can show it.  It only READS two clock registers.  Clock and voltage
 * stay with t550plat: speed requests from Windows are counted, not followed.
 *
 * fxppm ignores the speed counter unless the plug-in also claims performance
 * control, so that is claimed (read from fxppm.sys 10.0.19041).  No idle states
 * are offered; Windows then keeps its own idle (WFI).
 *
 * Safety: registration happens in AddDevice, so no device (Volume Up at the
 * Windows logo hides it) means no plug-in.  A start that ends without a shut
 * down within two minutes leaves Armed = 1, and the next start does not
 * register.  Parameters\Disable = 1 switches it off too.
 */
#include <ntddk.h>
#include <pepfx.h>
#include "../common/t550ioctl.h"

#define TAG             'pe5T'
#define APCS_PHYS       0x0B011000
#define APCS_CFG        0x54
#define PLL_PHYS        0x0B016000
#define PLL_L           0x04

#define NOMINAL_MHZ     1190
#define EFFICIENT_MHZ   400
#define LOWEST_MHZ      200
#define NCPU            4
#define NIDS            12

typedef struct _DEVEXT {
    PDEVICE_OBJECT Lower;
    BOOLEAN        Shutdown;
} DEVEXT;

typedef struct _CORE { ULONG Index; volatile LONG Desired; } CORE;

static struct {
    UNICODE_STRING  RegPath;
    volatile UCHAR *Apcs, *Pll;
    ULONG           SimMhz;             /* test in an emulator: no T550 hardware, report this */
    BOOLEAN         Registered;
    CORE            Core[NCPU];
    volatile LONG   Accepted, Reads, Sets, LastMhz;
    volatile LONG   PpmSeen[2], DpmSeen[2];     /* bit per notification number */
    volatile LONG   Ids;
    WCHAR           Id[NIDS][64];
    KEVENT          Stop;
    PVOID           Thread;
    PEP_KERNEL_INFORMATION Kernel;
} g;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_ADD_DEVICE PepAddDevice;
static DRIVER_UNLOAD PepUnload;
static KSTART_ROUTINE PepThread;
static PEPCALLBACKNOTIFYDPM PepDpm;
static PEPCALLBACKNOTIFYPPM PepPpm;
_Dispatch_type_(IRP_MJ_PNP) static DRIVER_DISPATCH PepPnp;
_Dispatch_type_(IRP_MJ_POWER) static DRIVER_DISPATCH PepPower;
_Dispatch_type_(IRP_MJ_SHUTDOWN) static DRIVER_DISPATCH PepShutdown;
static DRIVER_DISPATCH PepPass;

/* ---- registry (PASSIVE_LEVEL) ---- */
static HANDLE ParamKey(VOID)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING    sub = RTL_CONSTANT_STRING(L"Parameters");
    HANDLE            k = NULL, p = NULL;

    InitializeObjectAttributes(&oa, &g.RegPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&k, KEY_ALL_ACCESS, &oa))) {
        return NULL;
    }
    InitializeObjectAttributes(&oa, &sub, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, k, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&p, KEY_ALL_ACCESS, &oa, 0, NULL, 0, NULL))) {
        p = NULL;
    }
    ZwClose(k);
    return p;
}

static ULONG RegGet(PCWSTR Name)
{
    UCHAR                          buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 8];
    KEY_VALUE_PARTIAL_INFORMATION *v = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
    UNICODE_STRING                 n;
    ULONG                          len, r = 0;
    HANDLE                         k = ParamKey();

    if (k == NULL) {
        return 0;
    }
    RtlInitUnicodeString(&n, Name);
    if (NT_SUCCESS(ZwQueryValueKey(k, &n, KeyValuePartialInformation, v, sizeof(buf), &len)) &&
        v->Type == REG_DWORD && v->DataLength == sizeof(ULONG)) {
        RtlCopyMemory(&r, v->Data, sizeof(r));
    }
    ZwClose(k);
    return r;
}

static VOID RegPut(PCWSTR Name, ULONG Value, BOOLEAN Flush)
{
    UNICODE_STRING n;
    HANDLE         k = ParamKey();

    if (k != NULL) {
        RtlInitUnicodeString(&n, Name);
        (VOID)ZwSetValueKey(k, &n, 0, REG_DWORD, &Value, sizeof(Value));
        if (Flush) {
            (VOID)ZwFlushKey(k);
        }
        ZwClose(k);
    }
}

static VOID SaveState(VOID)
{
    WCHAR          name[4] = {L'I', L'd', L'A', 0};
    UNICODE_STRING n;
    LONG           i, count = min(g.Ids, NIDS);
    HANDLE         k;

    RegPut(L"Registered", g.Registered, FALSE);
    RegPut(L"CoresAccepted", (ULONG)g.Accepted, FALSE);
    RegPut(L"SpeedReads", (ULONG)g.Reads, FALSE);
    RegPut(L"SpeedRequests", (ULONG)g.Sets, FALSE);
    RegPut(L"LastMhz", (ULONG)g.LastMhz, FALSE);
    RegPut(L"PpmSeen0", (ULONG)g.PpmSeen[0], FALSE);
    RegPut(L"PpmSeen1", (ULONG)g.PpmSeen[1], FALSE);
    RegPut(L"DpmSeen0", (ULONG)g.DpmSeen[0], FALSE);
    RegPut(L"DpmSeen1", (ULONG)g.DpmSeen[1], FALSE);
    k = ParamKey();
    if (k != NULL) {
        for (i = 0; i < count; i++) {
            name[2] = (WCHAR)(L'A' + i);
            RtlInitUnicodeString(&n, name);
            (VOID)ZwSetValueKey(k, &n, 0, REG_SZ, g.Id[i], (ULONG)((wcslen(g.Id[i]) + 1) * sizeof(WCHAR)));
        }
        ZwClose(k);
    }
}

/* ---- the clock: same decoding as t550plat (dvfs.c, CfgToKhz); any IRQL, read only ---- */
static ULONG ReadMhz(VOID)
{
    ULONG cfg, src, dbl, khz = 0;

    if (g.SimMhz != 0) {
        return g.SimMhz;
    }
    if (g.Apcs == NULL || g.Pll == NULL) {
        return NOMINAL_MHZ;
    }
    cfg = READ_REGISTER_ULONG((volatile ULONG *)(g.Apcs + APCS_CFG));
    src = (cfg >> 8) & 7;
    dbl = (cfg & 0x1F) ? (cfg & 0x1F) + 1 : 2;
    if (src == 4) {
        khz = 1600000 / dbl;                                                        /* GPLL0, 800 MHz */
    } else if (src == 5) {
        khz = 19200 * (READ_REGISTER_ULONG((volatile ULONG *)(g.Pll + PLL_L)) & 0xFF) * 2 / dbl;    /* A53 PLL */
    }
    return (khz >= 100000 && khz <= 2000000) ? khz / 1000 : NOMINAL_MHZ;
}

/* ---- plug-in: devices ---- */
static BOOLEAN IsCore(PCUNICODE_STRING Id, ULONG *Index)
{
    USHORT n = Id->Length / sizeof(WCHAR), i;
    WCHAR  last, tail[] = L"CPU";

    if (n < 5) {
        return FALSE;
    }
    last = Id->Buffer[n - 1];
    if (last < L'0' || last >= L'0' + NCPU) {
        return FALSE;
    }
    *Index = last - L'0';
    if (g.SimMhz != 0) {                                /* emulator: \_SB.C000 ... C003 */
        return Id->Buffer[n - 5] == L'.' && Id->Buffer[n - 4] == L'C' && Id->Buffer[n - 2] == L'0';
    }
    for (i = 0; i < 3; i++) {                           /* tablet: \_SB.CPU0 ... CPU3 */
        if (Id->Buffer[n - 4 + i] != tail[i]) {
            return FALSE;
        }
    }
    return Id->Buffer[n - 5] == L'.';
}

static BOOLEAN PepDpm(ULONG Notification, PVOID Data)
{
    if (Notification < 64) {
        (VOID)InterlockedOr(&g.DpmSeen[Notification / 32], 1L << (Notification % 32));
    }
    /*
     * FALSE means "unknown question" and is fatal (bug check 0xA0, 0x605) for
     * PREPARE, ABANDON, REGISTER, UNREGISTER and WORK: "not my device" is TRUE
     * with DeviceAccepted = 0.  Found in the emulator, read from ntoskrnl 19041.
     */
    switch (Notification) {
    case PEP_DPM_PREPARE_DEVICE: {
        PEP_PREPARE_DEVICE *q = Data;
        ULONG               cpu;

        q->DeviceAccepted = (q->DeviceId != NULL && q->DeviceId->Buffer != NULL && IsCore(q->DeviceId, &cpu));
        return TRUE;
    }
    case PEP_DPM_ABANDON_DEVICE: {
        PEP_ABANDON_DEVICE *q = Data;
        ULONG               cpu;

        q->DeviceAccepted = (q->DeviceId != NULL && q->DeviceId->Buffer != NULL && IsCore(q->DeviceId, &cpu));
        return TRUE;
    }
    case PEP_DPM_REGISTER_DEVICE: {
        PEP_REGISTER_DEVICE_V2 *r = Data;
        ULONG                   cpu = 0;
        LONG                    slot = InterlockedIncrement(&g.Ids) - 1;

        r->DeviceAccepted = PepDeviceNotAccepted;
        if (r->DeviceId == NULL || r->DeviceId->Buffer == NULL) {
            return TRUE;
        }
        if (slot < NIDS) {
            USHORT c = min(r->DeviceId->Length, (USHORT)(sizeof(g.Id[0]) - sizeof(WCHAR)));

            RtlCopyMemory(g.Id[slot], r->DeviceId->Buffer, c);
        }
        if (!IsCore(r->DeviceId, &cpu)) {
            return TRUE;                                /* not ours: Windows goes on as without us */
        }
        r->DeviceHandle = (PEPHANDLE)&g.Core[cpu];
        r->DeviceAccepted = PepDeviceAccepted;
        (VOID)InterlockedIncrement(&g.Accepted);
        return TRUE;
    }
    case PEP_DPM_UNREGISTER_DEVICE:
        (VOID)InterlockedDecrement(&g.Accepted);
        return TRUE;
    case PEP_DPM_DEVICE_POWER_STATE:
        ((PEP_DEVICE_POWER_STATE *)Data)->Complete = TRUE;
        return TRUE;
    case PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE:
        ((PEP_NOTIFY_COMPONENT_IDLE_STATE *)Data)->Completed = TRUE;
        return TRUE;
    case PEP_DPM_WORK:
        ((PEP_WORK *)Data)->NeedWork = FALSE;
        return TRUE;
    case PEP_DPM_DEVICE_STARTED:
    case PEP_DPM_SYSTEM_LATENCY_UPDATE:
        return TRUE;
    default:
        return FALSE;
    }
}

/* ---- plug-in: processors; up to HIGH_LEVEL, on any core ---- */
static BOOLEAN PepPpm(PEPHANDLE Handle, ULONG Notification, PVOID Data)
{
    CORE *c = (CORE *)Handle;

    if (Notification < 64) {
        (VOID)InterlockedOr(&g.PpmSeen[Notification / 32], 1L << (Notification % 32));
    }
    if (c < &g.Core[0] || c > &g.Core[NCPU - 1]) {
        return FALSE;
    }
    switch (Notification) {
    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {
        PEP_PPM_QUERY_CAPABILITIES *q = Data;

        q->FeedbackCounterCount = 1;
        q->IdleStateCount = 0;
        q->PerformanceStatesSupported = TRUE;
        q->ParkingSupported = FALSE;
        q->DiscretePerformanceStateCount = 0;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS: {
        PEP_PPM_QUERY_FEEDBACK_COUNTERS *q = Data;

        if (q->Count < 1) {
            return FALSE;
        }
        RtlZeroMemory(&q->Counters[0], sizeof(q->Counters[0]));
        q->Counters[0].Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        q->Counters[0].Counter = PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        q->Counters[0].NominalRate = NOMINAL_MHZ;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_FEEDBACK_READ: {
        PEP_PPM_FEEDBACK_READ *q = Data;
        ULONG                  mhz = ReadMhz();

        q->InstantaneousValue = mhz;
        g.LastMhz = (LONG)mhz;
        (VOID)InterlockedIncrement(&g.Reads);
        return TRUE;
    }
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
        PEP_PPM_QUERY_PERF_CAPABILITIES *q = Data;

        q->HighestPerformance = NOMINAL_MHZ;
        q->NominalPerformance = NOMINAL_MHZ;
        q->LowestNonlinearPerformance = EFFICIENT_MHZ;
        q->LowestPerformance = LOWEST_MHZ;
        q->DomainId = 0;                                /* one clock for all four cores */
        q->DomainMembers = NCPU;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {
        PEP_PPM_PERF_CONSTRAINTS *q = Data;

        q->GuaranteedPerformanceLimit = NOMINAL_MHZ;
        q->LimitReasons = 0;
        return TRUE;
    }
    case PEP_NOTIFY_PPM_PERF_SET:
        c->Desired = (LONG)((PEP_PPM_PERF_SET *)Data)->DesiredPerformance;   /* not followed: t550plat decides */
        (VOID)InterlockedIncrement(&g.Sets);
        return TRUE;
    case PEP_NOTIFY_PPM_QUERY_PLATFORM_STATES:
        ((PEP_PPM_QUERY_PLATFORM_STATES *)Data)->PlatformStateCount = 0;
        return TRUE;
    case PEP_NOTIFY_PPM_LPI_SUPPORTED:
        ((PEP_PPM_LPI_SUPPORTED *)Data)->OverrideLpiStates = FALSE;
        return TRUE;
    default:
        return FALSE;
    }
}

/* ---- crash guard and status ---- */
static VOID PepThread(PVOID Context)
{
    LARGE_INTEGER t;
    ULONG         s;

    UNREFERENCED_PARAMETER(Context);
    RegPut(L"Armed", 1, TRUE);
    for (s = 1; ; s++) {
        t.QuadPart = -10000000LL * 5;
        if (KeWaitForSingleObject(&g.Stop, Executive, KernelMode, FALSE, &t) == STATUS_SUCCESS) {
            break;
        }
        if (s <= 6) {
            RegPut(L"Armed", 1, TRUE);      /* the first writes can come before the disk is writable */
        }
        if (s == 24) {
            RegPut(L"Armed", 0, TRUE);      /* two minutes without a crash */
        }
        if (s % 2 == 0) {
            SaveState();
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID Start(VOID)
{
    PEP_INFORMATION   info;
    OBJECT_ATTRIBUTES oa;
    PHYSICAL_ADDRESS  pa;
    HANDLE            h;
    ULONG             i;
    NTSTATUS          s;

    if (g.Registered) {
        return;
    }
    if (RegGet(L"Disable") != 0) {
        RegPut(L"State", 1, FALSE);                     /* switched off */
        return;
    }
    if (RegGet(L"Armed") != 0) {
        RegPut(L"State", 2, FALSE);                     /* the last start did not end cleanly: stay off once */
        RegPut(L"Armed", 0, FALSE);
        return;
    }
    g.SimMhz = RegGet(L"SimMhz");
    if (g.SimMhz == 0) {
        pa.QuadPart = APCS_PHYS;
        g.Apcs = MmMapIoSpaceEx(pa, 0x1000, PAGE_READONLY | PAGE_NOCACHE);
        pa.QuadPart = PLL_PHYS;
        g.Pll = MmMapIoSpaceEx(pa, 0x1000, PAGE_READONLY | PAGE_NOCACHE);
        if (g.Apcs == NULL || g.Pll == NULL) {
            RegPut(L"State", 3, FALSE);
            return;
        }
    }
    for (i = 0; i < NCPU; i++) {
        g.Core[i].Index = i;
    }
    RtlZeroMemory(&info, sizeof(info));
    info.Version = 2;                                   /* no ACPI method overrides wanted: version 2 */
    info.Size = FIELD_OFFSET(PEP_INFORMATION, AcceptAcpiNotification);
    info.AcceptDeviceNotification = PepDpm;
    info.AcceptProcessorNotification = PepPpm;
    g.Kernel.Version = 2;
    g.Kernel.Size = FIELD_OFFSET(PEP_KERNEL_INFORMATION, RequestCommon);
    s = PoFxRegisterPlugin(&info, &g.Kernel);
    RegPut(L"RegisterStatus", (ULONG)s, FALSE);
    RegPut(L"State", NT_SUCCESS(s) ? 0 : 4, FALSE);
    if (!NT_SUCCESS(s)) {
        return;
    }
    g.Registered = TRUE;                                /* for good: Windows cannot unregister a plug-in */
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, PepThread, NULL))) {
        (VOID)ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, &g.Thread, NULL);
        ZwClose(h);
    }
}

/* ---- plain PnP function driver ---- */
static NTSTATUS PepAddDevice(PDRIVER_OBJECT Driver, PDEVICE_OBJECT Pdo)
{
    PDEVICE_OBJECT dev;
    DEVEXT        *x;
    NTSTATUS       s = IoCreateDevice(Driver, sizeof(DEVEXT), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN,
                                      FALSE, &dev);

    if (!NT_SUCCESS(s)) {
        return s;
    }
    x = dev->DeviceExtension;
    x->Lower = IoAttachDeviceToDeviceStack(dev, Pdo);
    if (x->Lower == NULL) {
        IoDeleteDevice(dev);
        return STATUS_NO_SUCH_DEVICE;
    }
    x->Shutdown = NT_SUCCESS(IoRegisterShutdownNotification(dev));
    dev->Flags |= x->Lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE);
    Start();
    dev->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static NTSTATUS PepPass(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS PepShutdown(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    if (g.Registered) {
        RegPut(L"Armed", 0, TRUE);
        KeSetEvent(&g.Stop, IO_NO_INCREMENT, FALSE);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS PepPower(PDEVICE_OBJECT Dev, PIRP Irp)
{
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(((DEVEXT *)Dev->DeviceExtension)->Lower, Irp);
}

static NTSTATUS PepPnp(PDEVICE_OBJECT Dev, PIRP Irp)
{
    DEVEXT        *x = Dev->DeviceExtension;
    PDEVICE_OBJECT lower = x->Lower;
    UCHAR          minor = IoGetCurrentIrpStackLocation(Irp)->MinorFunction;
    NTSTATUS       s;

    if (minor == IRP_MN_QUERY_STOP_DEVICE || minor == IRP_MN_QUERY_REMOVE_DEVICE) {
        if (g.Registered) {                             /* the plug-in stays until the restart */
            Irp->IoStatus.Status = STATUS_UNSUCCESSFUL;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_UNSUCCESSFUL;
        }
    }
    if (minor == IRP_MN_START_DEVICE || minor == IRP_MN_CANCEL_REMOVE_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL ||
        minor == IRP_MN_CANCEL_STOP_DEVICE || minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_REMOVE_DEVICE ||
        minor == IRP_MN_QUERY_STOP_DEVICE || minor == IRP_MN_QUERY_REMOVE_DEVICE) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    s = IoCallDriver(lower, Irp);
    if (minor == IRP_MN_REMOVE_DEVICE) {
        if (x->Shutdown) {
            IoUnregisterShutdownNotification(Dev);
        }
        IoDetachDevice(lower);
        IoDeleteDevice(Dev);
    }
    return s;
}

static VOID PepUnload(PDRIVER_OBJECT Driver)
{
    UNREFERENCED_PARAMETER(Driver);                     /* only reached when nothing was registered */
    if (g.Apcs != NULL) MmUnmapIoSpace((PVOID)g.Apcs, 0x1000);
    if (g.Pll != NULL) MmUnmapIoSpace((PVOID)g.Pll, 0x1000);
    if (g.RegPath.Buffer != NULL) ExFreePoolWithTag(g.RegPath.Buffer, TAG);
}

/* ---- graphics memory for the GPU mode of t550disp (see t550ioctl.h) ---- */
static T550_GPU_MEM g_Mem;

static VOID MemAnswer(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    T550_GPU_MEM *m = Argument1;

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Argument2);
    if (m != NULL && m->Size == sizeof(*m)) {
        *m = g_Mem;
    }
}

/* at boot, before anything else has cut the memory into pieces; it is never given back */
static VOID MemReserve(VOID)
{
    static const ULONG             mb[] = {64, 48, 32};
    UNICODE_STRING                 key = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\" T550_DISP_REG);
    UNICODE_STRING                 val = RTL_CONSTANT_STRING(L"Full"), name = RTL_CONSTANT_STRING(T550_GPU_MEM_CALLBACK);
    UCHAR                          buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *v = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
    OBJECT_ATTRIBUTES              oa;
    PCALLBACK_OBJECT               cb;
    PHYSICAL_ADDRESS               lo, hi, any;
    ULONG                          len, i, full = 0;
    HANDLE                         k;

    InitializeObjectAttributes(&oa, &key, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&k, KEY_READ, &oa))) {
        return;
    }
    if (NT_SUCCESS(ZwQueryValueKey(k, &val, KeyValuePartialInformation, v, sizeof(buf), &len)) && v->Type == REG_DWORD &&
        v->DataLength == sizeof(ULONG)) {
        RtlCopyMemory(&full, v->Data, sizeof(full));
    }
    ZwClose(k);
    if (full != T550_FULL_ON) {
        return;
    }
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&cb, &oa, TRUE, TRUE))) {
        return;
    }
    lo.QuadPart = any.QuadPart = 0;
    hi.QuadPart = 0xFFFFFFFF;
    for (i = 0; i < ARRAYSIZE(mb) && g_Mem.Va == NULL; i++) {
        g_Mem.Bytes = (SIZE_T)mb[i] << 20;
        g_Mem.Va = MmAllocateContiguousMemorySpecifyCache(g_Mem.Bytes, lo, hi, any, MmWriteCombined);
    }
    if (g_Mem.Va == NULL) {
        ObDereferenceObject(cb);
        return;
    }
    g_Mem.Size = sizeof(g_Mem);
    g_Mem.Pa = MmGetPhysicalAddress(g_Mem.Va);
    if (ExRegisterCallback(cb, MemAnswer, NULL) == NULL) {
        MmFreeContiguousMemorySpecifyCache(g_Mem.Va, g_Mem.Bytes, MmWriteCombined);
        RtlZeroMemory(&g_Mem, sizeof(g_Mem));
        ObDereferenceObject(cb);
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegistryPath)
{
    ULONG i;

    KeInitializeEvent(&g.Stop, NotificationEvent, FALSE);
#pragma warning(suppress: 4996)
    g.RegPath.Buffer = ExAllocatePoolWithTag(NonPagedPoolNx, RegistryPath->Length + sizeof(WCHAR), TAG);
    if (g.RegPath.Buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    g.RegPath.MaximumLength = RegistryPath->Length + sizeof(WCHAR);
    RtlCopyUnicodeString(&g.RegPath, RegistryPath);
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) {
        Driver->MajorFunction[i] = PepPass;
    }
    Driver->MajorFunction[IRP_MJ_PNP] = PepPnp;
    Driver->MajorFunction[IRP_MJ_POWER] = PepPower;
    Driver->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = PepPower;
    Driver->MajorFunction[IRP_MJ_SHUTDOWN] = PepShutdown;
    Driver->DriverExtension->AddDevice = PepAddDevice;
    MemReserve();
    if (g_Mem.Va == NULL) {             /* with the memory given away this driver has to stay */
        Driver->DriverUnload = PepUnload;
    }
    return STATUS_SUCCESS;
}
