/*
 * keys.c - SM-T550 buttons, cover sensor and backlight.
 *
 *   Volume Up   TLMM GPIO107, active low   -> consumer Volume Up
 *   Volume Down PM8916 PON RESIN           -> consumer Volume Down
 *   Home        TLMM GPIO109, active low   -> Windows key
 *   Power       PM8916 PON KPDPWR          -> short press: screen off / on; hold: slide to shut down;
 *                                             long hold: nothing
 *   These are the normal jobs; T550 Drivers > Settings can give every button another one (T550_ACT_*).
 *   Cover       TLMM GPIO52 (hall sensor)  -> screen off when closed
 *   Backlight   TI LP8558 at 0x2C on GPIO24 (SDA) / GPIO25 (SCL), register
 *               0x00 = brightness (stock DT, board REV06/REV07).
 *
 * "Screen off" sets the LP8558 brightness to 0 (nothing else is touched).
 * When the user turns the screen off (power key, cover) the named event
 * \BaseNamedObjects\T550ScreenOn is cleared so the touch driver ignores
 * the dark panel.  The backlight also follows Windows' own display state
 * (Settings > Power: "turn off the screen after"): dimmed / off / on; a
 * touch then wakes it like any other input.  When the driver stops, the
 * screen is always turned back on.
 *
 * The power chip can restart the tablet by itself when the power key, or
 * Power and Volume Down together, are held for its "S1 + S2" time.  That is
 * the way out of a frozen Windows: the driver only reads both settings
 * (shown in the status) and never changes them.  A short press acts when the key is let go, so that a hold
 * can do something else.  While the user has the screen off, the power key
 * and Home always turn it on first, whatever they are set to.
 */
#include "../common/t550hw.h"
#include <initguid.h>
#include "../common/t550ioctl.h"
#include "../common/t550vhf.h"
#include "../common/t550act.h"
#include "../common/t550sig.h"

/* {6FE69556-704A-47A0-8F24-C28D936FDA47}: 0 = display off, 1 = on, 2 = dimmed */
DEFINE_GUID(T550_GUID_CONSOLE_DISPLAY_STATE, 0x6fe69556, 0x704a, 0x47a0, 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47);

#define GPIO_VOLUP      107
#define GPIO_HOME       109
#define GPIO_HALL       52
#define GPIO_BL_SDA     24
#define GPIO_BL_SCL     25
#define LP8558_ADDR     0x2C
#define LP8558_BRIGHT   0x00
#define PON_BASE        0x00800
#define PON_RT_STS      0x10
#define PON_KPDPWR      0x01
#define PON_RESIN       0x02
#define PON_S1_TIMER    0x40        /* KPDPWR_N_RESET_S1_TIMER, read only here */
#define PON_S2_TIMER    0x41
#define PON_S2_CNTL2    0x43        /* bit 7: forced restart on */
#define PON_COMBO       8           /* the same four registers for Power + Volume Down held together */

#define POLL_US         20000
#define COVER_STABLE    4           /* samples (about 100 ms) */

#define RID_KBD         1
#define RID_CONSUMER    2

static UCHAR g_ReportDescriptor[] = {
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x06,             /* Usage (Keyboard) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_KBD,          /*   Report ID */
    0x05, 0x07,             /*   Usage Page (Keyboard) */
    0x19, 0xE0,             /*   Usage Minimum (Left Control) */
    0x29, 0xE7,             /*   Usage Maximum (Right GUI) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x08,             /*   Report Count (8) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x03,             /*   Input (Const) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x06,             /*   Report Count (6) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x65,             /*   Logical Maximum (101) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x29, 0x65,             /*   Usage Maximum (101) */
    0x81, 0x00,             /*   Input (Data,Array) */
    0xC0,                   /* End Collection */

    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, RID_CONSUMER,     /*   Report ID */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x26, 0xFF, 0x03,       /*   Logical Maximum (1023) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x2A, 0xFF, 0x03,       /*   Usage Maximum (1023) */
    0x75, 0x10,             /*   Report Size (16) */
    0x95, 0x02,             /*   Report Count (2) */
    0x81, 0x00,             /*   Input (Data,Array) */
    0xC0,                   /* End Collection */
};

#pragma pack(push, 1)
typedef struct _KBD_REPORT {
    UCHAR ReportId;
    UCHAR Modifiers;
    UCHAR Reserved;
    UCHAR Keys[6];
} KBD_REPORT;

typedef struct _CONSUMER_REPORT {
    UCHAR  ReportId;
    USHORT Usage[2];
} CONSUMER_REPORT;
#pragma pack(pop)

typedef struct _KEYS {
    WDFDEVICE        Device;
    T550_LOG         Log;
    KGUARDED_MUTEX   Lock;
    VHFHANDLE        Vhf;
    BOOLEAN          VhfStarted;
    BOOLEAN          Disabled;

    T550_MMIO        Tlmm;
    T550_SPMI_PERIPH Pon;
    T550_I2C         Bl;
    T550_WORKER      Worker;
    BOOLEAN          Running;
    PKEVENT          ScreenOnEvent;
    HANDLE           ScreenOnHandle;
    PVOID            DisplayCb;

    /* settings */
    ULONG            CoverControl;
    ULONG            PowerLock;         /* lock Windows when the cover turns the screen off */
    ULONG            SavedBrightness;

    /* state */
    BOOLEAN          BlOk;
    UCHAR            Brightness;        /* level used when the screen is on */
    UCHAR            BootBrightness;
    BOOLEAN          ScreenOff;
    BOOLEAN          UserOff;           /* off by power key / cover: touch ignored */
    BOOLEAN          Dimmed;
    ULONG            WinDisplay;        /* last Windows display state */
    ULONG            Raw;               /* last sampled bits */
    ULONG            Stable;            /* debounced bits */
    ULONG            CoverOpenLevel;
    ULONG            CoverLevel;
    ULONG            CoverCount;
    BOOLEAN          CoverClosed;
    BOOLEAN          PonOk;
    ULONG            Presses[5];
    ULONG            Samples;
    PCALLBACK_OBJECT BoostCb;           /* to t550plat (t550sig.h) */

    /* button actions */
    T550_ACTQ        ActQ;
    ULONG            Act[T550_BTN_COUNT];       /* as set, 0 = normal */
    ULONG            Held[T550_BTN_COUNT];      /* key and media actions Windows was told are down */
    ULONG            Event[T550_BTN_COUNT];     /* for the service, sent when the lock is free */
    ULONG            PulseUp;                   /* power key actions: let go in the next sample */
    KBD_REPORT       LastKbd;
    CONSUMER_REPORT  LastCons;
    ULONGLONG        PkDownUs;                  /* when the power key was pressed */
    ULONG            PkFired;                   /* level already done during this press, 0 = none */
    ULONG            PkHoldMs, PkLongMs;
    ULONG            ResetMs;                   /* power chip's forced restart: S1 + S2, 0 = off or unknown */
    BOOLEAN          ResetKnown;
    ULONG            ComboMs;                   /* the same for Power + Volume Down */
    BOOLEAN          ComboKnown;
} KEYS, *PKEYS;

#define BIT_VOLUP   0x01
#define BIT_VOLDN   0x02
#define BIT_HOME    0x04
#define BIT_POWER   0x08

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(KEYS, KeysGet)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD KeysDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY KeysD0Entry;
static EVT_WDF_DEVICE_D0_EXIT KeysD0Exit;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP KeysCleanup;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL KeysIoctl;

static VOID RegSet(PCWSTR Name, ULONG Value)
{
    WDFKEY         key;
    UNICODE_STRING n;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&n, Name);
        (VOID)WdfRegistryAssignULong(key, &n, Value);
        WdfRegistryClose(key);
    }
}

static VOID Submit(PKEYS K, PVOID Report, ULONG Len, UCHAR Rid)
{
    HID_XFER_PACKET p;

    if (!K->VhfStarted) {
        return;
    }
    p.reportBuffer = (PUCHAR)Report;
    p.reportBufferLen = Len;
    p.reportId = Rid;
    (VOID)VhfReadReportSubmit(K->Vhf, &p);
}

static VOID SendKeyboard(PKEYS K, UCHAR Modifiers, UCHAR Key)
{
    KBD_REPORT r;

    RtlZeroMemory(&r, sizeof(r));
    r.ReportId = RID_KBD;
    r.Modifiers = Modifiers;
    r.Keys[0] = Key;
    Submit(K, &r, sizeof(r), RID_KBD);
}

/* tells Windows which keys are down; Force: also when nothing changed */
static VOID SendState(PKEYS K, BOOLEAN Force)
{
    KBD_REPORT      k;
    CONSUMER_REPORT c;
    USHORT          u[2];

    RtlZeroMemory(&k, sizeof(k));
    RtlZeroMemory(&c, sizeof(c));
    k.ReportId = RID_KBD;
    c.ReportId = RID_CONSUMER;
    T550ActReports(K->Held, T550_BTN_COUNT, &k.Modifiers, k.Keys, u, 2);
    c.Usage[0] = u[0];
    c.Usage[1] = u[1];
    if (Force || RtlCompareMemory(&k, &K->LastKbd, sizeof(k)) != sizeof(k)) {
        K->LastKbd = k;
        Submit(K, &k, sizeof(k), RID_KBD);
    }
    if (Force || RtlCompareMemory(&c, &K->LastCons, sizeof(c)) != sizeof(c)) {
        K->LastCons = c;
        Submit(K, &c, sizeof(c), RID_CONSUMER);
    }
}

/* ------------------------------------------------------------------ */
/* backlight                                                          */
/* ------------------------------------------------------------------ */
static NTSTATUS BlWrite(PKEYS K, UCHAR Level)
{
    NTSTATUS s;
    UCHAR    rb = 0;

    if (!K->BlOk) {
        return STATUS_DEVICE_NOT_READY;
    }
    s = T550I2cWrite8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, Level);
    if (NT_SUCCESS(s)) {
        s = T550I2cRead8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, &rb);
        if (NT_SUCCESS(s) && rb != Level) {
            s = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (!NT_SUCCESS(s)) {
        /* one retry after a bus recovery */
        T550I2cRecover(&K->Bl);
        s = T550I2cWrite8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, Level);
    }
    return s;
}

static VOID SignalTouch(PKEYS K, BOOLEAN Allowed)
{
    if (K->ScreenOnEvent != NULL) {
        if (Allowed) {
            KeSetEvent(K->ScreenOnEvent, IO_NO_INCREMENT, FALSE);
        } else {
            KeClearEvent(K->ScreenOnEvent);
        }
    }
}

static UCHAR DimLevel(PKEYS K)
{
    return (UCHAR)max(K->Brightness / 4, 8);
}

/* User = TRUE: power key / cover / Home / t550info; FALSE: Windows display state; Lock: Win+L when turned off */
static VOID SetScreen(PKEYS K, BOOLEAN Off, const CHAR *Why, BOOLEAN User, BOOLEAN Lock)
{
    if (Off == K->ScreenOff) {
        if (!Off) {
            K->UserOff = FALSE;
            SignalTouch(K, TRUE);
        }
        return;
    }
    if (!K->BlOk) {
        T550Log(&K->Log, "screen %s (%s) ignored: no backlight control", Off ? "off" : "on", Why);
        return;
    }
    if (Off) {
        if (NT_SUCCESS(BlWrite(K, 0))) {
            K->ScreenOff = TRUE;
            K->UserOff = User;
            if (User) {
                SignalTouch(K, FALSE);
                if (Lock) {
                    /* Win+L locks Windows */
                    SendKeyboard(K, HID_KBD_LEFT_GUI_BIT, HID_KBD_L);
                    SendKeyboard(K, 0, 0);
                    RtlZeroMemory(K->Held, sizeof(K->Held));    /* that report released every key */
                    SendState(K, TRUE);
                }
            }
        }
    } else {
        if (NT_SUCCESS(BlWrite(K, K->Dimmed ? DimLevel(K) : K->Brightness))) {
            K->ScreenOff = FALSE;
            K->UserOff = FALSE;
            SignalTouch(K, TRUE);
        }
    }
    T550Log(&K->Log, "screen %s (%s)", K->ScreenOff ? "off" : "on", Why);
}

/* Windows display state: PASSIVE_LEVEL, also called once at registration */
static NTSTATUS DisplayStateCallback(LPCGUID Setting, PVOID Value, ULONG ValueLength, PVOID Context)
{
    PKEYS K = (PKEYS)Context;
    ULONG state;

    UNREFERENCED_PARAMETER(Setting);
    if (Value == NULL || ValueLength < sizeof(ULONG)) {
        return STATUS_SUCCESS;
    }
    state = *(ULONG *)Value;
    KeAcquireGuardedMutex(&K->Lock);
    if (state != K->WinDisplay) {
        K->WinDisplay = state;
        if (state == 0) {
            SetScreen(K, TRUE, "Windows turned the display off", FALSE, FALSE);
        } else if (state == 2) {
            K->Dimmed = TRUE;
            if (!K->ScreenOff && K->BlOk) {
                (VOID)BlWrite(K, DimLevel(K));
                T550Log(&K->Log, "screen dimmed by Windows");
            }
        } else {
            BOOLEAN wasDimmed = K->Dimmed;

            K->Dimmed = FALSE;
            if (K->ScreenOff) {
                SetScreen(K, FALSE, "Windows turned the display on", FALSE, FALSE);
            } else if (wasDimmed && K->BlOk) {
                (VOID)BlWrite(K, K->Brightness);
            }
        }
    }
    KeReleaseGuardedMutex(&K->Lock);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* polling                                                            */
/* ------------------------------------------------------------------ */
static ULONG SampleButtons(PKEYS K)
{
    ULONG b = 0;
    UCHAR pon = 0;

    if (!T550TlmmGet(&K->Tlmm, GPIO_VOLUP)) {
        b |= BIT_VOLUP;
    }
    if (!T550TlmmGet(&K->Tlmm, GPIO_HOME)) {
        b |= BIT_HOME;
    }
    if (K->PonOk && NT_SUCCESS(T550SpmiReadOnce(&K->Pon, PON_RT_STS, &pon))) {
        if (pon & PON_RESIN) {
            b |= BIT_VOLDN;
        }
        if (pon & PON_KPDPWR) {
            b |= BIT_POWER;
        }
    } else {
        b |= (K->Stable & (BIT_VOLDN | BIT_POWER));     /* keep the last state on a read error */
    }
    return b;
}

/* ------------------------------------------------------------------ */
/* button actions (all with the lock held)                            */
/* ------------------------------------------------------------------ */
static ULONG BtnAction(PKEYS K, ULONG Btn)
{
    return K->Act[Btn] != T550_ACT_DEFAULT ? K->Act[Btn] : T550BtnNormal(Btn);
}

static VOID BtnDown(PKEYS K, ULONG Btn)
{
    ULONG a = BtnAction(K, Btn);

    switch (T550_ACT_KIND(a)) {
    case 1:
        if (a != T550_ACT_NONE) {
            SetScreen(K, !K->ScreenOff, g_ActBtn[Btn], TRUE, a == T550_ACT_LOCK);
        }
        break;
    case 2:
    case 3:
        if (K->UserOff && T550_ACT_KIND(a) == 2) {
            break;              /* dark screen: only volume and music keys work blind */
        }
        K->Held[Btn] = a;
        SendState(K, FALSE);
        break;
    default:
        if (!K->UserOff) {
            K->Event[Btn] = a;
        }
        break;
    }
}

static VOID BtnUp(PKEYS K, ULONG Btn)
{
    if (K->Held[Btn] != 0) {
        K->Held[Btn] = 0;
        SendState(K, FALSE);
    }
}

/* the long hold in ms, or 0 when it is off or would not end before the forced restart */
static ULONG PkLongMs(PKEYS K)
{
    ULONG ms = K->PkLongMs;

    if (BtnAction(K, T550_BTN_LONG) == T550_ACT_NONE) {
        return 0;
    }
    if (K->ResetMs != 0 && ms + 500 > K->ResetMs) {
        ms = K->ResetMs > 500 ? K->ResetMs - 500 : 0;
    }
    return ms >= K->PkHoldMs + 500 ? ms : 0;
}

static VOID PkDo(PKEYS K, ULONG Btn)
{
    ULONG a = BtnAction(K, Btn);

    T550Log(&K->Log, "%s: action %05x", g_ActBtn[Btn], a);
    if (K->ScreenOff) {
        SetScreen(K, FALSE, g_ActBtn[Btn], TRUE, FALSE);
        if (Btn == T550_BTN_POWER || T550_ACT_KIND(a) == 1) {
            return;             /* a dark screen: this press only turns it on */
        }
    }
    BtnDown(K, Btn);
    K->PulseUp |= 1u << Btn;
}

/* Held: the key is still down, not counting the sample in which it was pressed */
static VOID PkTick(PKEYS K, BOOLEAN Pressed, BOOLEAN Released, BOOLEAN Held)
{
    ULONGLONG now = T550NowUs();
    ULONG     ms, lng = PkLongMs(K);

    if (Pressed) {
        K->PkDownUs = now;
        K->PkFired = 0;
        return;
    }
    if (!Held && !Released) {
        return;
    }
    ms = (ULONG)min((now - K->PkDownUs) / 1000, 0xFFFFFFFFull);
    if (Held) {
        if (K->PkFired != 0) {
            return;
        }
        if (lng != 0 && ms >= lng) {
            K->PkFired = T550_BTN_LONG;
            PkDo(K, T550_BTN_LONG);
        } else if (lng == 0 && ms >= K->PkHoldMs) {
            K->PkFired = T550_BTN_HOLD;
            PkDo(K, T550_BTN_HOLD);
        }
    } else if (K->PkFired == 0) {
        PkDo(K, ms < K->PkHoldMs ? T550_BTN_POWER : T550_BTN_HOLD);     /* held, but let go before the long hold */
    }
}

/* reads (never writes) the power chip's forced-restart setting */
static BOOLEAN PkReadOne(PKEYS K, UCHAR Off, const CHAR *Name, ULONG *Ms)
{
    static const USHORT s1[16] = {0, 32, 56, 80, 138, 184, 272, 408, 608, 904, 1352, 2048, 3072, 4480, 6720, 10256};
    static const USHORT s2[8] = {0, 10, 50, 100, 250, 500, 1000, 2000};
    UCHAR t1 = 0, t2 = 0, c2 = 0;
    ULONG ms;

    if (!K->PonOk || !NT_SUCCESS(T550SpmiRead(&K->Pon, (UCHAR)(PON_S1_TIMER + Off), &t1)) ||
        !NT_SUCCESS(T550SpmiRead(&K->Pon, (UCHAR)(PON_S2_TIMER + Off), &t2)) ||
        !NT_SUCCESS(T550SpmiRead(&K->Pon, (UCHAR)(PON_S2_CNTL2 + Off), &c2))) {
        T550Log(&K->Log, "%s: forced restart time not readable", Name);
        return FALSE;
    }
    ms = (ULONG)s1[t1 & 0x0F] + s2[t2 & 0x07];
    *Ms = (c2 & 0x80) ? ms : 0;
    T550Log(&K->Log, "%s: forced restart %s, S1 %02x S2 %02x ctl2 %02x = %u ms", Name, (c2 & 0x80) ? "on" : "OFF", t1, t2,
            c2, ms);
    return TRUE;
}

static VOID PkReadReset(PKEYS K)
{
    K->ResetKnown = PkReadOne(K, 0, "power key", &K->ResetMs);
    K->ComboKnown = PkReadOne(K, PON_COMBO, "power + volume down", &K->ComboMs);
}

static VOID KeysTick(PVOID Context)
{
    PKEYS   K = (PKEYS)Context;
    ULONG   b, changed, level, i, event[T550_BTN_COUNT];
    BOOLEAN pkPressed = FALSE, pkReleased = FALSE;

    KeAcquireGuardedMutex(&K->Lock);
    K->Samples++;
    if (K->PulseUp != 0) {          /* power key actions: pressed in the last sample, let go in this one */
        for (i = 0; i < T550_BTN_COUNT; i++) {
            if (K->PulseUp & (1u << i)) {
                BtnUp(K, i);
            }
        }
        K->PulseUp = 0;
    }
    b = SampleButtons(K);
    if (b != K->Raw && K->BoostCb != NULL) {        /* the Home key opens the Start menu when it is let go: be at full speed by then */
        ExNotifyCallback(K->BoostCb, (PVOID)(ULONG_PTR)T550_BOOST_TOUCH, NULL);
    }

    /* debounce: accept a state seen in two samples in a row */
    if (b == K->Raw) {
        changed = b ^ K->Stable;
        if (changed != 0) {
            ULONG pressed = changed & b;

            K->Stable = b;
            if (pressed & BIT_VOLUP) K->Presses[0]++;
            if (pressed & BIT_VOLDN) K->Presses[1]++;
            if (pressed & BIT_HOME) K->Presses[2]++;
            if (pressed & BIT_POWER) K->Presses[3]++;

            if (changed & BIT_VOLUP) {
                (b & BIT_VOLUP) ? BtnDown(K, T550_BTN_VOLUP) : BtnUp(K, T550_BTN_VOLUP);
            }
            if (changed & BIT_VOLDN) {
                (b & BIT_VOLDN) ? BtnDown(K, T550_BTN_VOLDN) : BtnUp(K, T550_BTN_VOLDN);
            }
            if (changed & BIT_HOME) {
                if (!(b & BIT_HOME)) {
                    BtnUp(K, T550_BTN_HOME);
                } else if (K->ScreenOff) {
                    SetScreen(K, FALSE, "Home key", TRUE, FALSE);
                } else {
                    BtnDown(K, T550_BTN_HOME);
                }
            }
            pkPressed = (pressed & BIT_POWER) != 0;
            pkReleased = (changed & BIT_POWER) != 0 && !(b & BIT_POWER);
        }
    }
    PkTick(K, pkPressed, pkReleased, !pkPressed && (K->Stable & BIT_POWER) != 0);
    K->Raw = b;

    /* cover: act on a level that differs from the "open" level and is stable */
    level = T550TlmmGet(&K->Tlmm, GPIO_HALL);
    if (level == K->CoverLevel) {
        if (K->CoverCount < COVER_STABLE) {
            K->CoverCount++;
            if (K->CoverCount == COVER_STABLE) {
                BOOLEAN closed = (level != K->CoverOpenLevel);

                if (closed != K->CoverClosed) {
                    K->CoverClosed = closed;
                    K->Presses[4]++;
                    if (K->CoverControl) {
                        SetScreen(K, closed, closed ? "cover closed" : "cover opened", TRUE, K->PowerLock != 0);
                    }
                }
            }
        }
    } else {
        K->CoverLevel = level;
        K->CoverCount = 0;
    }
    RtlCopyMemory(event, K->Event, sizeof(event));
    RtlZeroMemory(K->Event, sizeof(K->Event));
    KeReleaseGuardedMutex(&K->Lock);
    for (i = 0; i < T550_BTN_COUNT; i++) {
        if (event[i] != 0 && !T550ActSend(&K->ActQ, i, event[i])) {
            T550Log(&K->Log, "%s: the T550 service is not listening", g_ActBtn[i]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* WDF                                                                */
/* ------------------------------------------------------------------ */
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, KeysDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

static ULONG RegGet(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG          v;

    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

static NTSTATUS KeysDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES        attr;
    WDF_IO_QUEUE_CONFIG          qcfg;
    VHF_CONFIG                   vcfg;
    WDFDEVICE                    dev;
    WDFKEY                       key;
    PKEYS                        K;
    NTSTATUS                     s;
    ULONG                        i;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = KeysD0Entry;
    pnp.EvtDeviceD0Exit = KeysD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, KEYS);
    attr.EvtCleanupCallback = KeysCleanup;
    s = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    K = KeysGet(dev);
    RtlZeroMemory(K, sizeof(*K));
    K->Device = dev;
    KeInitializeGuardedMutex(&K->Lock);
    s = T550ActInit(dev, &K->ActQ);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    T550LogInit(&K->Log);
    K->CoverControl = 1;
    K->CoverOpenLevel = 2;      /* 2 = take the level at start as "open" */
    K->PkHoldMs = T550_BTN_HOLDMS_DEFAULT;
    K->PkLongMs = T550_BTN_LONGMS_DEFAULT;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        K->Disabled = (RegGet(key, L"Disable", 0) != 0);
        K->CoverControl = RegGet(key, L"CoverControl", 1);
        K->PowerLock = RegGet(key, L"PowerLock", 0);
        K->SavedBrightness = RegGet(key, L"Brightness", 0);
        K->CoverOpenLevel = RegGet(key, L"CoverOpenLevel", 2);
        /* up to 1.0.38 PowerLock also locked Windows when the power key turned the screen off */
        for (i = T550_BTN_HOME; i < T550_BTN_COUNT; i++) {
            K->Act[i] = RegGet(key, g_ActReg[i], i == T550_BTN_POWER && K->PowerLock ? T550_ACT_LOCK : T550_ACT_DEFAULT);
            if (!T550ActValid(K->Act[i])) {
                K->Act[i] = T550_ACT_DEFAULT;
            }
        }
        i = RegGet(key, L"HoldMs", T550_BTN_HOLDMS_DEFAULT);
        K->PkHoldMs = (i >= 1000 && i <= 4000) ? i : T550_BTN_HOLDMS_DEFAULT;
        i = RegGet(key, L"LongMs", T550_BTN_LONGMS_DEFAULT);
        K->PkLongMs = (i >= 5000 && i <= 7000) ? i : T550_BTN_LONGMS_DEFAULT;
        WdfRegistryClose(key);
    }

    s = WdfDeviceCreateDeviceInterface(dev, &GUID_T550_KEYS, NULL);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = KeysIoctl;
    s = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) {
        return s;
    }

    VHF_CONFIG_INIT(&vcfg, WdfDeviceWdmGetDeviceObject(dev), (USHORT)sizeof(g_ReportDescriptor), g_ReportDescriptor);
    vcfg.VhfClientContext = K;
    vcfg.VendorID = 0x0EEF;
    vcfg.ProductID = 0x5503;
    vcfg.VersionNumber = 0x0100;
    s = VhfCreate(&vcfg, &K->Vhf);
    if (!NT_SUCCESS(s)) {
        T550Log(&K->Log, "VhfCreate failed 0x%08x", s);
        K->Vhf = NULL;
        return STATUS_SUCCESS;
    }
    s = VhfStart(K->Vhf);
    if (NT_SUCCESS(s)) {
        K->VhfStarted = TRUE;
    } else {
        T550Log(&K->Log, "VhfStart failed 0x%08x", s);
    }
    return STATUS_SUCCESS;
}

static VOID KeysCleanup(WDFOBJECT Object)
{
    PKEYS K = KeysGet((WDFDEVICE)Object);

    if (K->Vhf != NULL) {
        K->VhfStarted = FALSE;
        VhfDelete(K->Vhf, TRUE);
        K->Vhf = NULL;
    }
}

static NTSTATUS KeysD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PKEYS          K = KeysGet(Device);
    NTSTATUS       s;
    UNICODE_STRING name;
    UCHAR          v = 0;

    UNREFERENCED_PARAMETER(PreviousState);
    if (K->Disabled) {
        T550Log(&K->Log, "disabled in the registry");
        return STATUS_SUCCESS;
    }
    s = T550MmioMap(&K->Tlmm, TLMM_BASE, TLMM_SIZE);
    if (!NT_SUCCESS(s)) {
        T550Log(&K->Log, "TLMM map failed 0x%08x", s);
        return STATUS_SUCCESS;
    }
    /* same pin setup as the UEFI keypad: GPIO function, 2 mA, pull-up, input */
    T550TlmmConfig(&K->Tlmm, GPIO_VOLUP, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(&K->Tlmm, GPIO_HOME, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(&K->Tlmm, GPIO_HALL, 0, TLMM_PULL_UP, 2, FALSE);
    KeStallExecutionProcessor(50);

    K->PonOk = NT_SUCCESS(T550SpmiOpen(&K->Pon, PON_BASE));
    if (!K->PonOk) {
        T550Log(&K->Log, "PON not found on SPMI: no power / volume-down key");
    }

    PkReadReset(K);

    RtlInitUnicodeString(&name, T550_SCREEN_ON_EVENT);
    K->ScreenOnEvent = IoCreateNotificationEvent(&name, &K->ScreenOnHandle);
    SignalTouch(K, TRUE);

    /* backlight probe: read the brightness register */
    T550I2cInit(&K->Bl, &K->Tlmm, GPIO_BL_SDA, GPIO_BL_SCL, 4);
    if (NT_SUCCESS(T550I2cRead8(&K->Bl, LP8558_ADDR, LP8558_BRIGHT, &v))) {
        K->BlOk = TRUE;
        K->BootBrightness = v;
        K->Brightness = (v >= 8) ? v : 0xCD;
        if (K->SavedBrightness >= 8 && K->SavedBrightness <= 255) {
            K->Brightness = (UCHAR)K->SavedBrightness;
            (VOID)BlWrite(K, K->Brightness);
        }
        T550Log(&K->Log, "LP8558 backlight found, brightness %u (boot %u)", K->Brightness, v);
    } else {
        T550Log(&K->Log, "no LP8558 at 0x2C on GPIO24/25: screen off and brightness not available");
    }
    K->ScreenOff = FALSE;
    K->UserOff = FALSE;
    K->Dimmed = FALSE;
    K->WinDisplay = 1;

    K->CoverLevel = T550TlmmGet(&K->Tlmm, GPIO_HALL);
    K->CoverCount = COVER_STABLE;
    if (K->CoverOpenLevel > 1) {
        K->CoverOpenLevel = K->CoverLevel;
    }
    K->CoverClosed = (K->CoverLevel != K->CoverOpenLevel);
    T550Log(&K->Log, "cover sensor level %u (open level %u)", K->CoverLevel, K->CoverOpenLevel);

    K->Raw = K->Stable = SampleButtons(K);
    K->PkFired = T550_BTN_POWER;        /* a power key held since before the start does nothing */
    K->PulseUp = 0;
    K->BoostCb = T550SigOpen(T550_SIG_BOOST);
    s = T550WorkerStart(&K->Worker, POLL_US, FALSE, LOW_REALTIME_PRIORITY, KeysTick, K);
    if (NT_SUCCESS(s)) {
        K->Running = TRUE;
    } else {
        T550Log(&K->Log, "worker start failed 0x%08x", s);
    }
    if (K->BlOk) {
        s = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(Device), &T550_GUID_CONSOLE_DISPLAY_STATE,
                                           DisplayStateCallback, K, &K->DisplayCb);
        if (!NT_SUCCESS(s)) {
            K->DisplayCb = NULL;
            T550Log(&K->Log, "display state notification failed 0x%08x", s);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS KeysD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PKEYS K = KeysGet(Device);

    UNREFERENCED_PARAMETER(TargetState);
    if (K->DisplayCb != NULL) {
        PoUnregisterPowerSettingCallback(K->DisplayCb);
        K->DisplayCb = NULL;
    }
    if (K->Running) {
        T550WorkerStop(&K->Worker);
        K->Running = FALSE;
    }
    if (K->BoostCb != NULL) {
        ObDereferenceObject(K->BoostCb);
        K->BoostCb = NULL;
    }
    /* never leave the screen dark */
    K->Dimmed = FALSE;
    if (K->ScreenOff) {
        SetScreen(K, FALSE, "driver stopping", TRUE, FALSE);
    }
    RtlZeroMemory(K->Held, sizeof(K->Held));
    SendState(K, FALSE);
    K->Stable = 0;
    if (K->ScreenOnHandle != NULL) {
        SignalTouch(K, TRUE);
        ZwClose(K->ScreenOnHandle);
        K->ScreenOnHandle = NULL;
        K->ScreenOnEvent = NULL;
    }
    T550SpmiClose(&K->Pon);
    T550MmioUnmap(&K->Tlmm);
    K->BlOk = FALSE;
    return STATUS_SUCCESS;
}

static VOID KeysIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PKEYS    K = KeysGet(WdfIoQueueGetDevice(Queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    size_t   info = 0;

    UNREFERENCED_PARAMETER(InLen);
    if (Code == IOCTL_T550_BTN_WAIT) {
        if (T550ActWait(&K->ActQ, Request, OutLen, &s)) {
            return;             /* completed when a button needs the service */
        }
    } else if (Code == IOCTL_T550_GET_STATUS) {
        CHAR     *buf;
        size_t    len;
        T550_TEXT t;
        ULONG     i;

        s = WdfRequestRetrieveOutputBuffer(Request, 256, (PVOID *)&buf, &len);
        if (NT_SUCCESS(s)) {
            T550TextInit(&t, buf, len);
            T550Text(&t, "T550 buttons driver 1.0%s\r\n", K->Disabled ? " (DISABLED in the registry)" : "");
            KeAcquireGuardedMutex(&K->Lock);
            T550Text(&t, "Buttons now    : %s%s%s%s\r\n", (K->Stable & BIT_VOLUP) ? "VolUp " : "",
                     (K->Stable & BIT_VOLDN) ? "VolDown " : "", (K->Stable & BIT_HOME) ? "Home " : "",
                     (K->Stable & BIT_POWER) ? "Power " : "");
            T550Text(&t, "Presses        : VolUp %u, VolDown %u, Home %u, Power %u, cover changes %u\r\n",
                     K->Presses[0], K->Presses[1], K->Presses[2], K->Presses[3], K->Presses[4]);
            T550Text(&t, "Screen         : %s%s, brightness %u (boot %u), backlight chip %s, Windows display %s\r\n",
                     K->ScreenOff ? (K->UserOff ? "off (by you)" : "off (by Windows)") : "on",
                     K->Dimmed ? " dimmed" : "", K->Brightness, K->BootBrightness, K->BlOk ? "found" : "not found",
                     K->WinDisplay == 0 ? "off" : K->WinDisplay == 2 ? "dimmed" : "on");
            T550Text(&t, "Cover          : %s (sensor %u, open level %u), cover control %s, lock on cover %s\r\n",
                     K->CoverClosed ? "closed" : "open", K->CoverLevel, K->CoverOpenLevel,
                     K->CoverControl ? "on" : "off", K->PowerLock ? "on" : "off");
            T550Text(&t, "I2C (backlight): %u transfers, %u errors; power key chip %s; VHF %s\r\n",
                     K->Bl.Transfers, K->Bl.Errors, K->PonOk ? "OK" : "missing",
                     K->VhfStarted ? "started" : "NOT started");
            for (i = T550_BTN_HOME; i < T550_BTN_COUNT; i++) {
                T550Text(&t, "Button         : %s = ", g_ActBtn[i]);
                T550ActText(&t, BtnAction(K, i));
                T550Text(&t, "%s", K->Act[i] == T550_ACT_DEFAULT ? " (normal)" : " (changed)");
                if (i == T550_BTN_HOLD) {
                    T550Text(&t, ", after %u ms", K->PkHoldMs);
                } else if (i == T550_BTN_LONG && BtnAction(K, i) != T550_ACT_NONE) {
                    T550Text(&t, ", after %u ms%s", PkLongMs(K), PkLongMs(K) == 0 ? " = OFF: too close to the forced restart" : "");
                }
                T550Text(&t, "\r\n");
            }
            T550Text(&t, "Button service : %u actions sent, %u could not be sent\r\n", K->ActQ.Sent, K->ActQ.Unsent);
            if (K->ResetKnown) {
                T550Text(&t, "Forced restart : %s%u ms (power chip; never changed by the driver)\r\n",
                         K->ResetMs ? "after holding the power key " : "OFF in the power chip, ", K->ResetMs);
            } else {
                T550Text(&t, "Forced restart : unknown (power chip not readable)\r\n");
            }
            if (K->ComboKnown) {
                T550Text(&t, "Restart keys   : Power + Volume Down %s%u ms\r\n", K->ComboMs ? "after " : "OFF, ", K->ComboMs);
            } else {
                T550Text(&t, "Restart keys   : unknown (power chip not readable)\r\n");
            }
            KeReleaseGuardedMutex(&K->Lock);
            T550Text(&t, "\r\nLog:\r\n");
            t.Used += T550LogDump(&K->Log, t.Buf + t.Used, t.Size - t.Used);
            info = min(t.Used + 1, len);
        }
    } else if (Code == IOCTL_T550_SET_VALUE) {
        T550_SET_VALUE *in;

        s = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(s)) {
            PCWSTR regName = NULL;
            ULONG  regValue = 0;

            KeAcquireGuardedMutex(&K->Lock);
            switch (in->Key) {
            case T550_KEY_KEYS_BRIGHTNESS:
                if (in->Value < 8 || in->Value > 255) {
                    s = STATUS_INVALID_PARAMETER;
                } else if (!K->BlOk) {
                    s = STATUS_DEVICE_NOT_READY;
                } else {
                    K->Brightness = (UCHAR)in->Value;
                    if (!K->ScreenOff) {
                        s = BlWrite(K, K->Brightness);
                    }
                    regName = L"Brightness";
                    regValue = (ULONG)in->Value;
                }
                break;
            case T550_KEY_KEYS_SCREEN:
                SetScreen(K, in->Value != 1, "t550info", TRUE, in->Value == 2);
                break;
            case T550_KEY_KEYS_COVER:
                K->CoverControl = in->Value ? 1 : 0;
                regName = L"CoverControl";
                regValue = K->CoverControl;
                break;
            case T550_KEY_KEYS_POWERLOCK:
                K->PowerLock = in->Value ? 1 : 0;
                regName = L"PowerLock";
                regValue = K->PowerLock;
                break;
            case T550_KEY_BTN_HOLDMS:
            case T550_KEY_BTN_LONGMS: {
                BOOLEAN hold = in->Key == T550_KEY_BTN_HOLDMS;

                if (hold ? (in->Value < 1000 || in->Value > 4000) : (in->Value < 5000 || in->Value > 7000)) {
                    s = STATUS_INVALID_PARAMETER;
                    break;
                }
                if (hold) {
                    K->PkHoldMs = (ULONG)in->Value;
                } else {
                    K->PkLongMs = (ULONG)in->Value;
                }
                regName = hold ? L"HoldMs" : L"LongMs";
                regValue = (ULONG)in->Value;
                break;
            }
            default:
                if (in->Key >= T550_KEY_BTN_ACT + T550_BTN_HOME && in->Key < T550_KEY_BTN_ACT + T550_BTN_COUNT &&
                    in->Value >= 0 && T550ActValid((ULONG)in->Value)) {
                    ULONG btn = in->Key - T550_KEY_BTN_ACT;

                    BtnUp(K, btn);      /* nothing may stay down under the old meaning */
                    K->Act[btn] = (ULONG)in->Value;
                    regName = g_ActReg[btn];
                    regValue = (ULONG)in->Value;
                } else {
                    s = STATUS_INVALID_PARAMETER;
                }
                break;
            }
            KeReleaseGuardedMutex(&K->Lock);
            if (regName != NULL) {
                RegSet(regName, regValue);
            }
        }
    }
    WdfRequestCompleteWithInformation(Request, s, info);
}
