/*
 * als.c - SM-T550 ambient light sensor (Capella CM3323) as a Windows HID
 * sensor through VHF.  It sits on the rotation sensor's I2C bus (GPIO 6/7),
 * address 0x10, so it is read by that driver's worker.
 *
 * Registers: 16-bit, low byte first.  0x00 = configuration (bit 0 = shut down,
 * bits 6:4 = integration time, 0 = 40 ms), 0x08..0x0B = red, green, blue, white.
 *
 * Lux = green x ALS_CLUX_PER_STEP / 100.  The scale is an ESTIMATE (no data
 * sheet table at hand): the status text shows the raw values to correct it.
 */
#include "../common/t550hw.h"
#include "../common/t550vhf.h"
#include "als.h"

#define ALS_ADDR            0x10
#define ALS_CONF            0x00
#define   ALS_CONF_ON       0x00
#define   ALS_CONF_OFF      0x01
#define ALS_RED             0x08
#define ALS_CLUX_PER_STEP   18
#define ALS_MAX_CLUX        (65535u * ALS_CLUX_PER_STEP)
#define ALS_PERIOD_MIN_MS   200         /* the stock driver's period */

#define RID_ALS             1
#define U16(u)              0x0A, ((u) & 0xFF), ((u) >> 8)

/* selectors count from 1, see accel.c */
#define SEL_MAX             6
#define CONNECTION_PC       1
#define REPORTING_NONE      1
#define REPORTING_ALL       2
#define REPORTING_NONE_WAKE 4
#define REPORTING_ALL_WAKE  5
#define POWER_D0            2
#define POWER_OFF           6
#define STATE_READY         2
#define STATE_NO_DATA       4
#define STATE_INITIALIZING  5
#define EVENT_STATE_CHANGED 2
#define EVENT_DATA_UPDATED  4
#define EVENT_POLL_RESPONSE 5

static UCHAR g_AlsDescriptor[] = {
    0x05, 0x20,                         /* Usage Page (Sensor) */
    0x09, 0x41,                         /* Usage (Ambient Light) */
    0xA1, 0x00,                         /* Collection (Physical) */
    0x85, RID_ALS,

    /* ---- feature report ---- */
    U16(0x0309),                        /*   Sensor Connection Type */
    0x15, 0x00, 0x25, 0x02, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02, U16(0x0830), U16(0x0831), U16(0x0832), 0xB1, 0x00, 0xC0,
    U16(0x0316),                        /*   Reporting State */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02, U16(0x0840), U16(0x0841), U16(0x0842), U16(0x0843), U16(0x0844), U16(0x0845), 0xB1, 0x00, 0xC0,
    U16(0x0319),                        /*   Power State */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02, U16(0x0850), U16(0x0851), U16(0x0852), U16(0x0853), U16(0x0854), U16(0x0855), 0xB1, 0x00, 0xC0,
    U16(0x0201),                        /*   Sensor State */
    0x15, 0x00, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02, U16(0x0800), U16(0x0801), U16(0x0802), U16(0x0803), U16(0x0804), U16(0x0805), U16(0x0806),
    0xB1, 0x00, 0xC0,
    U16(0x030E),                        /*   Report Interval (ms) */
    0x15, 0x00, 0x27, 0xFF, 0xFF, 0xFF, 0xFF, 0x75, 0x20, 0x95, 0x01, 0x55, 0x00, 0xB1, 0x02,
    U16(0xE4D1),                        /*   Illuminance | Change Sensitivity, relative percent */
    0x15, 0x00, 0x26, 0x10, 0x27, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0E, 0xB1, 0x02,

    /* ---- input report ---- */
    U16(0x0201),                        /*   Sensor State */
    0x15, 0x00, 0x25, 0x06, 0x75, 0x08, 0x95, 0x01, 0x55, 0x00,
    0xA1, 0x02, U16(0x0800), U16(0x0801), U16(0x0802), U16(0x0803), U16(0x0804), U16(0x0805), U16(0x0806),
    0x81, 0x00, 0xC0,
    U16(0x0202),                        /*   Sensor Event */
    0x15, 0x00, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01,
    0xA1, 0x02, U16(0x0810), U16(0x0811), U16(0x0812), U16(0x0813), U16(0x0814), U16(0x0815), 0x81, 0x00, 0xC0,
    U16(0x04D1),                        /*   Illuminance, 0.01 lux */
    0x15, 0x00, 0x27, 0xFF, 0xFF, 0xFF, 0x7F, 0x75, 0x20, 0x95, 0x01, 0x55, 0x0E, 0x81, 0x02,
    0xC0
};

#pragma pack(push, 1)
typedef struct _ALS_FEATURE {
    UCHAR  ReportId, ConnectionType, ReportingState, PowerState, SensorState;
    ULONG  Interval;
    USHORT SensPct;
} ALS_FEATURE;
typedef struct _ALS_INPUT {
    UCHAR ReportId, SensorState, Event;
    ULONG CentiLux;
} ALS_INPUT;
#pragma pack(pop)
C_ASSERT(sizeof(ALS_FEATURE) == 11);
C_ASSERT(sizeof(ALS_INPUT) == 7);

static EVT_VHF_ASYNC_OPERATION AlsGetFeature;
static EVT_VHF_ASYNC_OPERATION AlsSetFeature;
static EVT_VHF_ASYNC_OPERATION AlsGetInput;

/* ---- chip ---- */
static NTSTATUS ChipConf(PALS L, UCHAR Conf)
{
    UCHAR w[3] = {ALS_CONF, Conf, 0};

    return T550I2cXfer(L->Bus, ALS_ADDR, w, sizeof(w), NULL, 0);
}

static NTSTATUS ChipRead(PALS L)
{
    USHORT   v[4];
    ULONG    i;
    KIRQL    irql;
    NTSTATUS s;

    for (i = 0; i < 4; i++) {
        UCHAR d[2];

        s = T550I2cReadBlock(L->Bus, ALS_ADDR, (UCHAR)(ALS_RED + i), d, 2);
        if (!NT_SUCCESS(s)) {
            return s;
        }
        v[i] = (USHORT)(d[0] | (d[1] << 8));
    }
    RtlCopyMemory(L->Rgbw, v, sizeof(v));
    L->Reads++;
    KeAcquireSpinLock(&L->Lock, &irql);
    L->CentiLux = min((ULONG)v[1] * ALS_CLUX_PER_STEP, ALS_MAX_CLUX);
    KeReleaseSpinLock(&L->Lock, irql);
    return STATUS_SUCCESS;
}

static VOID SetState(PALS L, UCHAR State, BOOLEAN *Changed)
{
    KIRQL irql;

    KeAcquireSpinLock(&L->Lock, &irql);
    *Changed = (L->SensorState != State);
    L->SensorState = State;
    KeReleaseSpinLock(&L->Lock, irql);
}

static VOID Send(PALS L, UCHAR Event)
{
    ALS_INPUT       r;
    HID_XFER_PACKET p;
    KIRQL           irql;

    if (!L->VhfStarted) {
        return;
    }
    r.ReportId = RID_ALS;
    r.Event = Event;
    KeAcquireSpinLock(&L->Lock, &irql);
    r.SensorState = L->SensorState;
    r.CentiLux = L->CentiLux;
    KeReleaseSpinLock(&L->Lock, irql);
    p.reportBuffer = (PUCHAR)&r;
    p.reportBufferLen = sizeof(r);
    p.reportId = RID_ALS;
    if (NT_SUCCESS(VhfReadReportSubmit(L->Vhf, &p))) {
        L->Reports++;
        L->LastSent = r.CentiLux;
    }
}

VOID AlsTick(PALS L, ULONGLONG NowUs)
{
    UCHAR   rep, pwr;
    ULONG   ms, lux, diff;
    USHORT  pct;
    BOOLEAN next, changed, wanted;
    KIRQL   irql;

    if (NowUs < L->NextUs) {
        return;
    }
    KeAcquireSpinLock(&L->Lock, &irql);
    rep = L->ReportingState;
    pwr = L->PowerState;
    ms = L->IntervalMs;
    pct = L->SensPct;
    KeReleaseSpinLock(&L->Lock, irql);

    if (!L->ChipOk) {
        L->Tries++;
        if (!NT_SUCCESS(ChipConf(L, ALS_CONF_ON))) {
            if (L->Tries == 1) {
                T550Log(L->Log, "no CM3323 light sensor at 0x10 yet");
            }
            SetState(L, STATE_NO_DATA, &changed);
            if (changed) {
                Send(L, EVENT_STATE_CHANGED);
            }
            L->NextUs = NowUs + (L->Tries < 20 ? 3000000 : 60000000);
            return;
        }
        T550Log(L->Log, "CM3323 light sensor answers (try %u)", L->Tries);
        L->ChipOk = TRUE;
        L->Active = TRUE;
        L->Fails = 0;
        L->NextUs = NowUs + 100000;     /* first measurement */
        return;
    }
    if (pwr == POWER_OFF) {
        if (L->Active && NT_SUCCESS(ChipConf(L, ALS_CONF_OFF))) {
            L->Active = FALSE;
        }
        L->NextUs = NowUs + 250000;
        return;
    }
    if (!L->Active) {
        if (NT_SUCCESS(ChipConf(L, ALS_CONF_ON))) {
            L->Active = TRUE;
        }
        L->NextUs = NowUs + 100000;
        return;
    }
    L->NextUs = NowUs + (ULONGLONG)max(min(ms, 1000u), ALS_PERIOD_MIN_MS) * 1000;
    if (!NT_SUCCESS(ChipRead(L))) {
        if (++L->Fails >= 10) {
            T550Log(L->Log, "light sensor: 10 failed reads, starting again");
            L->ChipOk = FALSE;
            L->Active = FALSE;
        }
        return;
    }
    L->Fails = 0;
    SetState(L, STATE_READY, &changed);
    if (changed) {
        Send(L, EVENT_STATE_CHANGED);
    }
    wanted = rep != REPORTING_NONE && rep != REPORTING_NONE_WAKE;
    if (!wanted) {
        return;                         /* Windows may still poll: the value stays current */
    }
    KeAcquireSpinLock(&L->Lock, &irql);
    next = L->SendNext;
    L->SendNext = FALSE;
    lux = L->CentiLux;
    KeReleaseSpinLock(&L->Lock, irql);
    diff = lux > L->LastSent ? lux - L->LastSent : L->LastSent - lux;
    if (next || rep == REPORTING_ALL || rep == REPORTING_ALL_WAKE ||
        (diff != 0 && (ULONGLONG)diff * 10000 >= (ULONGLONG)L->LastSent * pct)) {
        Send(L, EVENT_DATA_UPDATED);
    }
}

VOID AlsReset(PALS L)
{
    L->ChipOk = FALSE;
    L->Active = FALSE;
    L->Tries = 0;
    L->NextUs = 0;
}

VOID AlsOff(PALS L)
{
    if (L->ChipOk) {
        (VOID)ChipConf(L, ALS_CONF_OFF);
    }
    L->ChipOk = FALSE;
    L->Active = FALSE;
}

/* ---- VHF callbacks: may run at DISPATCH_LEVEL, spin lock only ---- */
static VOID AlsGetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PALS        L = (PALS)Ctx;
    ALS_FEATURE f = {0};
    NTSTATUS    s = STATUS_INVALID_PARAMETER;
    KIRQL       irql;

    UNREFERENCED_PARAMETER(OpCtx);
    KeAcquireSpinLock(&L->Lock, &irql);
    if (Pkt->reportId == RID_ALS && Pkt->reportBufferLen >= sizeof(f)) {
        f.ReportId = RID_ALS;
        f.ConnectionType = CONNECTION_PC;
        f.ReportingState = L->ReportingState;
        f.PowerState = L->PowerState;
        f.SensorState = L->SensorState;
        f.Interval = L->IntervalMs;
        f.SensPct = L->SensPct;
        L->GetFeatures++;
        s = STATUS_SUCCESS;
    } else {
        L->BadRequests++;
    }
    KeReleaseSpinLock(&L->Lock, irql);
    if (NT_SUCCESS(s)) {
        RtlCopyMemory(Pkt->reportBuffer, &f, sizeof(f));
    }
    VhfAsyncOperationComplete(Op, s);
}

static VOID AlsSetFeature(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PALS        L = (PALS)Ctx;
    ALS_FEATURE f = {0};
    BOOLEAN     ok = Pkt->reportId == RID_ALS && Pkt->reportBufferLen >= sizeof(f);
    KIRQL       irql;

    UNREFERENCED_PARAMETER(OpCtx);
    if (ok) {
        RtlCopyMemory(&f, Pkt->reportBuffer, sizeof(f));
    }
    KeAcquireSpinLock(&L->Lock, &irql);
    if (ok) {
        L->SetFeatures++;
        if (f.ReportingState >= 1 && f.ReportingState <= SEL_MAX) {
            L->ReportingState = f.ReportingState;
        }
        if (f.PowerState >= 1 && f.PowerState <= SEL_MAX) {
            L->PowerState = f.PowerState;
        }
        if (f.Interval != 0) {
            L->IntervalMs = max(min(f.Interval, 1000u), ALS_PERIOD_MIN_MS);
        }
        L->SensPct = min(f.SensPct, 10000);
        L->SendNext = TRUE;
    } else {
        L->BadRequests++;
    }
    KeReleaseSpinLock(&L->Lock, irql);
    VhfAsyncOperationComplete(Op, ok ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
}

static VOID AlsGetInput(PVOID Ctx, VHFOPERATIONHANDLE Op, PVOID OpCtx, PHID_XFER_PACKET Pkt)
{
    PALS      L = (PALS)Ctx;
    ALS_INPUT r = {0};
    BOOLEAN   ok = Pkt->reportId == RID_ALS && Pkt->reportBufferLen >= sizeof(r);
    KIRQL     irql;

    UNREFERENCED_PARAMETER(OpCtx);
    KeAcquireSpinLock(&L->Lock, &irql);
    if (ok) {
        r.ReportId = RID_ALS;
        r.SensorState = L->SensorState;
        r.Event = EVENT_POLL_RESPONSE;
        r.CentiLux = L->CentiLux;
        L->GetInputs++;
    } else {
        L->BadRequests++;
    }
    KeReleaseSpinLock(&L->Lock, irql);
    if (ok) {
        RtlCopyMemory(Pkt->reportBuffer, &r, sizeof(r));
    }
    VhfAsyncOperationComplete(Op, ok ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER);
}

/* ---- set-up; a failure here never stops the rotation sensor ---- */
VOID AlsCreate(PALS L, PDEVICE_OBJECT Dev, PT550_LOG Log, PT550_I2C Bus)
{
    VHF_CONFIG cfg;
    NTSTATUS   s;

    RtlZeroMemory(L, sizeof(*L));
    L->Log = Log;
    L->Bus = Bus;
    KeInitializeSpinLock(&L->Lock);
    L->ReportingState = REPORTING_NONE;
    L->PowerState = POWER_D0;
    L->SensorState = STATE_INITIALIZING;
    L->IntervalMs = 500;
    L->SensPct = 500;                   /* 5 % */

    VHF_CONFIG_INIT(&cfg, Dev, (USHORT)sizeof(g_AlsDescriptor), g_AlsDescriptor);
    cfg.VhfClientContext = L;
    cfg.VendorID = 0x0EEF;
    cfg.ProductID = 0x550D;
    cfg.VersionNumber = 0x0100;
    cfg.EvtVhfAsyncOperationGetFeature = AlsGetFeature;
    cfg.EvtVhfAsyncOperationSetFeature = AlsSetFeature;
    cfg.EvtVhfAsyncOperationGetInputReport = AlsGetInput;
    s = VhfCreate(&cfg, &L->Vhf);
    if (!NT_SUCCESS(s)) {
        L->Vhf = NULL;
        T550Log(Log, "light sensor: VhfCreate failed 0x%08x", s);
        return;
    }
    s = VhfStart(L->Vhf);
    L->VhfStarted = NT_SUCCESS(s);
    if (!L->VhfStarted) {
        T550Log(Log, "light sensor: VhfStart failed 0x%08x", s);
    }
}

VOID AlsDelete(PALS L)
{
    if (L->Vhf != NULL) {
        L->VhfStarted = FALSE;
        VhfDelete(L->Vhf, TRUE);
        L->Vhf = NULL;
    }
}

VOID AlsStatus(PALS L, T550_TEXT *T)
{
    ULONG c = L->CentiLux;

    T550Text(T, "Light sensor   : %s, about %u.%02u lux, %u reads, %u reports to Windows%s\r\n",
             L->ChipOk ? "CM3323 working" : "NOT found", c / 100, c % 100, L->Reads, L->Reports,
             L->VhfStarted ? "" : " (Windows device not created)");
    T550Text(T, "Light raw      : red %u  green %u  blue %u  white %u\r\n", L->Rgbw[0], L->Rgbw[1], L->Rgbw[2],
             L->Rgbw[3]);
    T550Text(T, "Light, Windows : reporting %u, power %u, every %u ms, change %u.%02u %%; %u get, %u set, %u input, "
             "%u refused\r\n", L->ReportingState, L->PowerState, L->IntervalMs, L->SensPct / 100, L->SensPct % 100,
             L->GetFeatures, L->SetFeatures, L->GetInputs, L->BadRequests);
}
