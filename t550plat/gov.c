/*
 * gov.c - CPU frequency governor modelled on Android's "interactive"
 * governor, plus the stock msm-thermal limits, the overclock limits and the
 * Windows power settings: battery saver, power plan, minimum / maximum
 * processor state, and the power mode slider (sent by the T550 service,
 * because Windows 10 has no kernel notification for it).
 *
 * Load = busiest CPU's non-idle share over the last sample, from
 * ZwQuerySystemInformation(SystemProcessorPerformanceInformation).
 */
#include "plat.h"
#include "../common/t550sig.h"

typedef struct _SPPI {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;   /* includes idle time */
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG         InterruptCount;
} SPPI;

#define SystemProcessorPerformanceInformation 8

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(
    _In_ ULONG SystemInformationClass,
    _Out_writes_bytes_opt_(SystemInformationLength) PVOID SystemInformation,
    _In_ ULONG SystemInformationLength,
    _Out_opt_ PULONG ReturnLength);

#define GOV_PERIOD_US           30000
#define MIN_SAMPLE_US           80000
#define ABOVE_HISPEED_DELAY_US  40000
#define THERMAL_EVERY           8       /* ticks: about 250 ms like stock poll-ms */
#define UP_FAIL_HOLD_US         1000000 /* after a failed change up: stay below that speed for 1 s */
#define BOOST_TOUCH_US          1000000 /* the highest speed until so long after a touch: that is when menus and windows open */
#define BOOST_PICTURE_US        120000  /* while pictures follow each other (an animation): at least the profile's high speed */
#define BOOST_PICTURE_GAP_US    60000
#define BOOST_PICTURES          4

/* target load per frequency (percent): stock interactive values; profiles shift them */
static const ULONG s_TargetLoad[NFREQ] = { 75, 75, 80, 85, 90, 90, 90, 90, 90, 90, 90 };

typedef struct _GOV_PROFILE {
    const CHAR *Name;
    ULONG       CapIdx;         /* highest speed of the profile (IDX_TOP: whatever is allowed) */
    ULONG       FloorIdx;       /* lowest speed of the profile */
    ULONG       HispeedIdx;     /* jump target at high load (IDX_TOP: the highest allowed) */
    ULONG       GoHispeedLoad;  /* percent */
    LONG        TargetAdj;      /* added to the target loads: higher = slower to speed up */
} GOV_PROFILE;

/*
 * Named after the Windows 10 power slider: its default position "Better
 * performance" is the balanced scheme (reported as EffectivePowerModeBalanced;
 * Windows 11 calls it "Balanced").  PROF_PERF is used only for game mode,
 * mixed reality and the legacy high performance overlay (the only systems
 * that report EffectivePowerModeHighPerformance).
 */
static const GOV_PROFILE s_Prof[NPROF] = {
    { "battery saver",      IDX_800,  0,       IDX_533,       99,  10 },
    { "better battery",     IDX_1094, 0,       IDX_800,       95,   5 },
    { "better performance", IDX_TOP,  0,       IDX_998,       90,   0 },
    { "high performance",   IDX_TOP,  IDX_400, IDX_STOCK_TOP, 80, -10 },
    { "best performance",   IDX_TOP,  IDX_800, IDX_TOP,       70, -15 },
};

#include "powerguids.h"   /* compared with the Windows SDK by tools\guidcheck.c in CI */

ULONG KhzToIdxCeil(ULONG Khz)
{
    ULONG i;

    for (i = 0; i < NFREQ; i++) {
        if (g_Freq[i].Khz >= Khz) {
            return i;
        }
    }
    return NFREQ - 1;
}

ULONG KhzToIdxFloor(ULONG Khz)
{
    ULONG i, r = 0;

    for (i = 0; i < NFREQ; i++) {
        if (g_Freq[i].Khz <= Khz) {
            r = i;
        }
    }
    return r;
}

/* highest speed the hardware, the fuses, the overclock setting and (without voltage control) the voltage allow */
ULONG GovTopIdx(PPLAT P)
{
    ULONG top = IDX_STOCK_TOP;
    LONG  oc = InterlockedCompareExchange(&P->OcKhz, 0, 0);

    if (InterlockedCompareExchange(&P->OcOn, 0, 0) && oc >= (LONG)g_Freq[IDX_OC_FIRST].Khz) {
        top = KhzToIdxFloor((ULONG)oc);
    }
    top = min(top, P->MaxIdxAllowed);
    if (!P->VoltOk) {
        while (top > 0 && !DvfsOkWithoutVolt(P, top)) {
            top--;
        }
    }
    return top;
}

/* profile for the automatic mode, from the Windows power settings */
static ULONG ChooseProfile(PPLAT P)
{
    LONG win = InterlockedCompareExchange(&P->WinMode, 0, 0);
    LONG plan = InterlockedCompareExchange(&P->PlanKind, 0, 0);

    if (InterlockedCompareExchange(&P->SaverOn, 0, 0) == 1 || win == WINMODE_BATTERY_SAVER) {
        return PROF_SAVER;
    }
    if (plan == 2) {
        return PROF_BATTERY;            /* "Power saver" plan */
    }
    if (plan == 1) {
        return PROF_MAXPERF;            /* "High performance" plan */
    }
    switch (win) {
    case WINMODE_BETTER_BATTERY:
        return PROF_BATTERY;
    case WINMODE_HIGH_PERF:
    case WINMODE_GAME:
    case WINMODE_MIXED_REALITY:
        return PROF_PERF;
    case WINMODE_MAX_PERF:
        return PROF_MAXPERF;
    default:
        return PROF_BALANCED;
    }
}

static ULONG SampleLoad(PPLAT P)
{
    SPPI    *cur = (SPPI *)P->PerfBuf;
    SPPI    *prev = (SPPI *)P->PrevPerf;
    ULONG    ret = 0, i, n, maxLoad = 0;
    NTSTATUS s;

    s = ZwQuerySystemInformation(SystemProcessorPerformanceInformation, cur, P->PerfBufSize, &ret);
    if (!NT_SUCCESS(s) || ret < sizeof(SPPI)) {
        return P->Load;
    }
    n = ret / sizeof(SPPI);
    if (n > P->NumCpu) {
        n = P->NumCpu;
    }
    for (i = 0; i < n; i++) {
        LONGLONG idle = cur[i].IdleTime.QuadPart - prev[i].IdleTime.QuadPart;
        LONGLONG total = (cur[i].KernelTime.QuadPart - prev[i].KernelTime.QuadPart) +
                         (cur[i].UserTime.QuadPart - prev[i].UserTime.QuadPart);
        ULONG    load = 0;

        if (total > 0) {
            if (idle < 0) {
                idle = 0;
            }
            if (idle > total) {
                idle = total;
            }
            load = (ULONG)(((total - idle) * 100) / total);
        }
        if (i < ARRAYSIZE(P->LoadCpu)) {
            P->LoadCpu[i] = load;
        }
        if (load > maxLoad) {
            maxLoad = load;
        }
    }
    RtlCopyMemory(prev, cur, n * sizeof(SPPI));
    return maxLoad;
}

static VOID ThermalUpdate(PPLAT P)
{
    PTSENS S = &P->Tsens;
    LONG   t = -1000;
    ULONG  i;

    TsensRead(P);
    for (i = 0; i < TSENS_N; i++) {
        if ((g_TsensHwId[i] == 4 || g_TsensHwId[i] == 5) && S->Valid[i] && S->DegC[i] > t) {
            t = S->DegC[i];
        }
    }
    P->CpuTempValid = (t > -1000);
    if (!P->CpuTempValid) {
        P->ThermalCapIdx = IDX_998;     /* no temperature: stay below the top speeds */
        P->ThermalFloorIdx = 0;
        P->OcHot = TRUE;                /* and no overclock */
        return;
    }
    P->CpuTemp = t;

    /* overclock speeds only while the CPU is below 70 C (back on below 62 C) */
    if (t >= OC_HOT_C) {
        P->OcHot = TRUE;
    } else if (t < OC_COOL_C) {
        P->OcHot = FALSE;
    }

    /* stock msm-thermal: limit 80 C, hysteresis 10 C, freq-step 2 (counted from the speed in use) */
    if (t >= 80) {
        ULONG from = min(P->ThermalCapIdx, P->CurIdx);

        P->ThermalCapIdx = (from > IDX_400 + 2) ? from - 2 : IDX_400;
    } else if (t < 70) {
        P->ThermalCapIdx = min(P->ThermalCapIdx + 2, (ULONG)IDX_TOP);
    }
    /* core-limit-temp 85 C (stock takes a core offline): cap at 800 MHz instead */
    if (t >= 85 && P->ThermalCapIdx > IDX_800) {
        P->ThermalCapIdx = IDX_800;
    }
    /* freq-mitigation 105 C -> 400 MHz, hysteresis 15 C */
    if (t >= 105) {
        P->Hot105 = TRUE;
    } else if (t < 90) {
        P->Hot105 = FALSE;
    }
    /* vdd-restriction below 5 C (hysteresis 10 C): keep at least the NOM corner */
    if (t < 5) {
        P->ThermalFloorIdx = IDX_533;
    } else if (t > 15) {
        P->ThermalFloorIdx = 0;
    }
}

/* lowers the limit and remembers what did it, for the "Limited to" line (shown live by the app) */
static VOID Cap(ULONG *MaxIdx, const CHAR **Why, ULONG Idx, const CHAR *Reason)
{
    if (Idx < *MaxIdx) {
        *MaxIdx = Idx;
        *Why = Reason;
    }
}

/*
 * The load alone comes too late and says too little: one thread that wanders over four processors looks like a quiet
 * system, while every step of a dragged window takes one and a half times as long.  So a finger on the screen means full
 * speed at once, as with Android's touch boost.  t550touch, t550disp -> here; PASSIVE_LEVEL.
 */
static CALLBACK_FUNCTION BoostSignal;
static VOID BoostSignal(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    PPLAT           P = (PPLAT)Context;
    const ULONGLONG now = T550NowUs();
    ULONG           want;

    UNREFERENCED_PARAMETER(Argument2);
    if (P == NULL) {
        return;
    }
    if ((ULONG_PTR)Argument1 == T550_BOOST_TOUCH) {
        (VOID)InterlockedExchange64(&P->TouchUs, (LONG64)now);
        want = P->TouchIdx;
    } else if ((ULONG_PTR)Argument1 == T550_BOOST_PICTURE) {        /* only one thread of t550disp sends these */
        const ULONGLONG last = (ULONGLONG)InterlockedExchange64(&P->PictureUs, (LONG64)now);

        P->PictureRun = now - last < BOOST_PICTURE_GAP_US ? P->PictureRun + 1 : 1;
        want = P->PictureRun >= BOOST_PICTURES ? P->PictureIdx : 0;
    } else {
        return;
    }
    if (P->CurIdx < want && InterlockedExchange(&P->Kicked, 1) == 0) {
        P->Kicks++;
        T550WorkerKick(&P->Worker);
    }
}

static VOID GovTick(PVOID Context)
{
    const CHAR        *why;
    PPLAT              P = (PPLAT)Context;
    const GOV_PROFILE *pr;
    ULONGLONG          now, since;
    ULONG              load, cur, target, maxIdx, minIdx, mode, userMax, top, prof, hispeed, tries;
    LONG               pct;
    BOOLEAN            boost;

    (VOID)InterlockedExchange(&P->Kicked, 0);
    MemTick(P);
    load = SampleLoad(P);       /* outside the lock: worker-only data */

    KeAcquireGuardedMutex(&P->Lock);

    now = T550NowUs();
    P->Load = load;
    if (P->TickCount++ % THERMAL_EVERY == 0) {
        ThermalUpdate(P);
    }
    cur = P->CurIdx;
    P->TimeInIdxUs[cur] += now - P->IdxSinceUs;
    since = now - P->IdxSinceUs;
    P->IdxSinceUs = now;

    if (!P->HwOk) {
        KeReleaseGuardedMutex(&P->Lock);
        return;
    }

    /* limits: hardware, overclock, thermal, settings */
    mode = (ULONG)InterlockedCompareExchange(&P->Mode, 0, 0);
    userMax = (ULONG)InterlockedCompareExchange(&P->UserMaxKhz, 0, 0);
    top = GovTopIdx(P);
    maxIdx = top;
    why = !P->VoltOk ? "voltage control is off since this start: restart the tablet" :
          (top < IDX_STOCK_TOP) ? "the chip's higher speeds did not start: restart the tablet" :
          InterlockedCompareExchange(&P->OcOn, 0, 0) ? "overclock is on" : "stock maximum, overclock is off";
    if (!P->PllOk || (P->Rpm.Ready == FALSE)) {
        Cap(&maxIdx, &why, IDX_800, "the chip's higher speeds did not start: restart the tablet");
    }
    Cap(&maxIdx, &why, P->ThermalCapIdx, "CPU too warm");
    if (P->OcHot) {
        Cap(&maxIdx, &why, IDX_STOCK_TOP, "overclock is paused: CPU too warm");
    } else if (now < P->OcFromUs) {
        Cap(&maxIdx, &why, IDX_STOCK_TOP, "overclock starts 30 seconds after Windows");
    }
    if (P->Hot105) {
        Cap(&maxIdx, &why, IDX_400, "CPU much too hot");
    }
    if (userMax != 0) {
        Cap(&maxIdx, &why, KhzToIdxFloor(userMax), "your speed limit");
    }
    if (P->CfgMaxKhz != 0) {
        Cap(&maxIdx, &why, KhzToIdxFloor(P->CfgMaxKhz), "MaxKhz in the registry");
    }
    if (now < P->UpFailUntilUs && P->UpFailIdx > 0) {
        Cap(&maxIdx, &why, P->UpFailIdx - 1, "a higher speed was just refused, trying again");
    }

    /* profile: battery saver mode, or the Windows power settings in the automatic mode */
    prof = (mode == T550_PLAT_MODE_SAVER) ? PROF_SAVER :
           (mode == T550_PLAT_MODE_AUTO) ? ChooseProfile(P) : PROF_BALANCED;
    pr = &s_Prof[prof];
    P->Profile = prof;
    if (mode == T550_PLAT_MODE_AUTO || mode == T550_PLAT_MODE_SAVER) {
        Cap(&maxIdx, &why, pr->CapIdx, (mode == T550_PLAT_MODE_SAVER) ? "speed mode: battery saver" :
            "Windows power mode");
    }
    minIdx = max(KhzToIdxCeil(P->CfgMinKhz), (mode == T550_PLAT_MODE_AUTO) ? pr->FloorIdx : 0);
    minIdx = max(minIdx, P->ThermalFloorIdx);
    if (mode == T550_PLAT_MODE_AUTO) {
        /* power plan "maximum / minimum processor state", as a share of the highest speed */
        pct = InterlockedCompareExchange(&P->ProcMaxPct, 0, 0);
        if (pct >= 0 && pct < 100) {
            Cap(&maxIdx, &why, KhzToIdxFloor((ULONG)((ULONGLONG)g_Freq[top].Khz * (ULONG)pct / 100)),
                "Windows power plan");
        }
        pct = InterlockedCompareExchange(&P->ProcMinPct, 0, 0);
        if (pct > 0) {
            minIdx = max(minIdx, KhzToIdxCeil((ULONG)((ULONGLONG)g_Freq[top].Khz * (ULONG)min(pct, 100) / 100)));
        }
    }
    if (minIdx > maxIdx) {
        minIdx = maxIdx;
    }
    P->LimIdx = maxIdx;
    P->LimWhy = why;
    hispeed = (pr->HispeedIdx >= IDX_TOP) ? maxIdx : min(pr->HispeedIdx, maxIdx);
    P->HispeedIdx = hispeed;

    /* a finger, an animation */
    boost = mode == T550_PLAT_MODE_AUTO && prof != PROF_SAVER;
    P->TouchIdx = boost ? maxIdx : 0;
    P->PictureIdx = boost ? hispeed : 0;
    if (boost && now - (ULONGLONG)InterlockedCompareExchange64(&P->TouchUs, 0, 0) < BOOST_TOUCH_US) {
        minIdx = maxIdx;
        P->TouchTimeUs += since;
    } else if (boost && P->PictureRun >= BOOST_PICTURES &&
               now - (ULONGLONG)InterlockedCompareExchange64(&P->PictureUs, 0, 0) < BOOST_PICTURE_US) {
        minIdx = max(minIdx, hispeed);
        P->PictureTimeUs += since;
    }

    /* interactive-style choice */
    if (mode == T550_PLAT_MODE_MAX) {
        target = maxIdx;
    } else if (mode == T550_PLAT_MODE_FIXED) {
        target = KhzToIdxFloor((ULONG)InterlockedCompareExchange(&P->FixedKhz, 0, 0));
    } else {
        if (load >= pr->GoHispeedLoad && cur < hispeed) {
            target = hispeed;
            P->HispeedSinceUs = now;
        } else {
            ULONGLONG want = (ULONGLONG)g_Freq[cur].Khz * load;
            ULONG     i;

            target = NFREQ - 1;
            for (i = 0; i < NFREQ; i++) {
                LONG tl = (LONG)s_TargetLoad[i] + pr->TargetAdj;

                tl = max(30, min(tl, 99));
                if ((ULONGLONG)g_Freq[i].Khz * (ULONG)tl >= want) {
                    target = i;
                    break;
                }
            }
            /* above_hispeed_delay */
            if (target > hispeed && target > cur && now - P->HispeedSinceUs < ABOVE_HISPEED_DELAY_US) {
                target = max(cur, hispeed);
            }
        }
        /* min_sample_time before going down */
        if (target >= cur) {
            P->HoldUntilUs = now + MIN_SAMPLE_US;
        } else if (now < P->HoldUntilUs) {
            target = cur;
        }
    }
    if (target > maxIdx) {
        target = maxIdx;
    }
    if (target < minIdx) {
        target = minIdx;
    }

    /* change; a refused step up is retried one speed lower (at most three tries a tick) */
    for (tries = 0; tries < 3 && target != cur && P->HwOk; tries++) {
        NTSTATUS s = DvfsSetIndex(P, target);

        if (NT_SUCCESS(s) || target < cur) {
            break;
        }
        T550Log(&P->Log, "gov: %u -> %u kHz refused (0x%08x)", g_Freq[cur].Khz, g_Freq[target].Khz, s);
        P->UpFailIdx = target;
        P->UpFailUntilUs = now + UP_FAIL_HOLD_US;
        cur = P->CurIdx;            /* a failed change may have left the clock elsewhere */
        if (target == 0 || target - 1 <= cur) {
            break;
        }
        target--;
    }
    if (P->CurIdx >= hispeed && cur < hispeed) {
        P->HispeedSinceUs = now;
    }
    DvfsMaintenance(P);
    KeReleaseGuardedMutex(&P->Lock);
}

/* ------------------------------------------------------------------ */
/* Windows power settings (power plan, processor state, battery saver) */
/* ------------------------------------------------------------------ */
static BOOLEAN GuidIs(LPCGUID A, const GUID *B)
{
    return RtlCompareMemory(A, B, sizeof(GUID)) == sizeof(GUID);
}

static POWER_SETTING_CALLBACK PowerSettingCb;

static NTSTATUS PowerSettingCb(LPCGUID SettingGuid, PVOID Value, ULONG ValueLength, PVOID Context)
{
    PPLAT P = (PPLAT)Context;
    ULONG v = 0;

    if (SettingGuid == NULL || Value == NULL || P == NULL) {
        return STATUS_SUCCESS;
    }
    if (GuidIs(SettingGuid, &T550_GUID_POWERSCHEME_PERSONALITY)) {
        GUID g;
        LONG kind = 3;

        if (ValueLength >= sizeof(GUID)) {
            RtlCopyMemory(&g, Value, sizeof(GUID));
            if (GuidIs(&g, &T550_GUID_TYPICAL_POWER_SAVINGS)) {
                kind = 0;
            } else if (GuidIs(&g, &T550_GUID_MIN_POWER_SAVINGS)) {
                kind = 1;
            } else if (GuidIs(&g, &T550_GUID_MAX_POWER_SAVINGS)) {
                kind = 2;
            }
            InterlockedExchange(&P->PlanKind, kind);
        }
        return STATUS_SUCCESS;
    }
    if (ValueLength < sizeof(ULONG)) {
        return STATUS_SUCCESS;
    }
    RtlCopyMemory(&v, Value, sizeof(ULONG));
    if (GuidIs(SettingGuid, &T550_GUID_PROCESSOR_THROTTLE_MAXIMUM)) {
        InterlockedExchange(&P->ProcMaxPct, (LONG)min(v, 100u));
    } else if (GuidIs(SettingGuid, &T550_GUID_PROCESSOR_THROTTLE_MINIMUM)) {
        InterlockedExchange(&P->ProcMinPct, (LONG)min(v, 100u));
    } else if (GuidIs(SettingGuid, &T550_GUID_POWER_SAVING_STATUS)) {
        InterlockedExchange(&P->SaverOn, v ? 1 : 0);
    }
    return STATUS_SUCCESS;
}

VOID PowerSettingsRegister(PPLAT P)
{
    static const GUID *const guids[5] = {
        &T550_GUID_POWERSCHEME_PERSONALITY, &T550_GUID_PROCESSOR_THROTTLE_MAXIMUM,
        &T550_GUID_PROCESSOR_THROTTLE_MINIMUM, &T550_GUID_POWER_SAVING_STATUS, NULL};
    ULONG i;

    for (i = 0; i < ARRAYSIZE(P->PsReg) && guids[i] != NULL; i++) {
        if (P->PsReg[i] == NULL) {
            NTSTATUS s = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(P->Device), guids[i],
                                                        PowerSettingCb, P, &P->PsReg[i]);

            if (!NT_SUCCESS(s)) {
                P->PsReg[i] = NULL;
                T550Log(&P->Log, "power setting %u: registration failed 0x%08x", i, s);
            }
        }
    }
}

VOID PowerSettingsUnregister(PPLAT P)
{
    ULONG i;

    for (i = 0; i < ARRAYSIZE(P->PsReg); i++) {
        if (P->PsReg[i] != NULL) {
            (VOID)PoUnregisterPowerSettingCallback(P->PsReg[i]);
            P->PsReg[i] = NULL;
        }
    }
}

NTSTATUS GovStart(PPLAT P)
{
    NTSTATUS s;
    ULONG    ret = 0;

    P->NumCpu = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (P->NumCpu == 0 || P->NumCpu > 64) {
        P->NumCpu = 4;
    }
    P->PerfBufSize = P->NumCpu * sizeof(SPPI);
#pragma warning(push)
#pragma warning(disable: 4996)
    P->PerfBuf = ExAllocatePoolWithTag(NonPagedPoolNx, P->PerfBufSize, T550_POOL_TAG);
    P->PrevPerf = ExAllocatePoolWithTag(NonPagedPoolNx, P->PerfBufSize, T550_POOL_TAG);
#pragma warning(pop)
    if (P->PerfBuf == NULL || P->PrevPerf == NULL) {
        GovStop(P);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(P->PerfBuf, P->PerfBufSize);
    RtlZeroMemory(P->PrevPerf, P->PerfBufSize);
    (VOID)ZwQuerySystemInformation(SystemProcessorPerformanceInformation, P->PrevPerf, P->PerfBufSize, &ret);

    P->ThermalCapIdx = IDX_TOP;
    P->ThermalFloorIdx = 0;
    P->TickCount = 0;
    P->IdxSinceUs = T550NowUs();
    P->HoldUntilUs = P->IdxSinceUs + 2000000;   /* stay at the boot speed for 2 s */

    s = T550WorkerStart(&P->Worker, GOV_PERIOD_US, FALSE, LOW_REALTIME_PRIORITY, GovTick, P);
    if (!NT_SUCCESS(s)) {
        GovStop(P);
        return s;
    }
    P->WorkerRunning = TRUE;
    P->BoostCb = T550SigOpen(T550_SIG_BOOST);
    P->BoostReg = P->BoostCb != NULL ? ExRegisterCallback(P->BoostCb, BoostSignal, P) : NULL;
    return STATUS_SUCCESS;
}

VOID GovStop(PPLAT P)
{
    if (P->BoostReg != NULL) {
        ExUnregisterCallback(P->BoostReg);      /* waits for one that is under way */
        P->BoostReg = NULL;
    }
    if (P->BoostCb != NULL) {
        ObDereferenceObject(P->BoostCb);
        P->BoostCb = NULL;
    }
    if (P->WorkerRunning) {
        T550WorkerStop(&P->Worker);
        P->WorkerRunning = FALSE;
    }
    if (P->PerfBuf != NULL) {
        ExFreePoolWithTag(P->PerfBuf, T550_POOL_TAG);
        P->PerfBuf = NULL;
    }
    if (P->PrevPerf != NULL) {
        ExFreePoolWithTag(P->PrevPerf, T550_POOL_TAG);
        P->PrevPerf = NULL;
    }
}

VOID GovStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *modes[] = { "auto (by load)", "battery saver (max 800 MHz)", "maximum", "fixed" };
    /* EFFECTIVE_POWER_MODE 0..6, with the Windows 10 slider names */
    static const CHAR *winModes[] = { "battery saver", "better battery", "better performance (balanced)",
                                      "high performance (legacy slider)", "best performance", "game mode",
                                      "mixed reality" };
    static const CHAR *plans[] = { "balanced", "high performance", "power saver", "other" };
    ULONG     mode = (ULONG)InterlockedCompareExchange(&P->Mode, 0, 0);
    LONG      win = InterlockedCompareExchange(&P->WinMode, 0, 0);
    LONG      plan = InterlockedCompareExchange(&P->PlanKind, 0, 0);
    LONG      saver = InterlockedCompareExchange(&P->SaverOn, 0, 0);
    LONG      pmin = InterlockedCompareExchange(&P->ProcMinPct, 0, 0);
    LONG      pmax = InterlockedCompareExchange(&P->ProcMaxPct, 0, 0);
    ULONG     i;
    ULONGLONG total = 0;

    if (mode == T550_PLAT_MODE_FIXED) {
        T550Text(T, "Mode           : fixed %u MHz, user cap %u MHz\r\n",
                 (ULONG)InterlockedCompareExchange(&P->FixedKhz, 0, 0) / 1000,
                 (ULONG)InterlockedCompareExchange(&P->UserMaxKhz, 0, 0) / 1000);
    } else {
        T550Text(T, "Mode           : %s, user cap %u MHz\r\n", mode < 4 ? modes[mode] : "?",
                 (ULONG)InterlockedCompareExchange(&P->UserMaxKhz, 0, 0) / 1000);
    }
    if (P->LimWhy != NULL) {
        T550Text(T, "Limited to     : %u MHz (%s)\r\n", g_Freq[P->LimIdx % NFREQ].Khz / 1000, P->LimWhy);
    }
    if (mode == T550_PLAT_MODE_MAX || mode == T550_PLAT_MODE_FIXED) {
        T550Text(T, "Profile        : - (not used in this mode)\r\n");
    } else {
        T550Text(T, "Profile        : %s (jump to %u MHz at %u %% load)\r\n", s_Prof[P->Profile % NPROF].Name,
                 g_Freq[P->HispeedIdx % NFREQ].Khz / 1000, s_Prof[P->Profile % NPROF].GoHispeedLoad);
    }
    T550Text(T, "Windows power  : mode %s, battery saver %s, plan %s, ",
             (win >= 0 && win <= 6) ? winModes[win] : "unknown (T550 service not running)",
             saver < 0 ? "?" : (saver ? "ON" : "off"), (plan >= 0 && plan <= 3) ? plans[plan] : "?");
    if (pmin >= 0 && pmax >= 0) {
        T550Text(T, "processor state %d..%d %%\r\n", pmin, pmax);
    } else {
        T550Text(T, "processor state ?\r\n");
    }
    T550Text(T, "Load           : %u %% (CPU0-3: %u %u %u %u)\r\n", P->Load,
             P->LoadCpu[0], P->LoadCpu[1], P->LoadCpu[2], P->LoadCpu[3]);
    T550Text(T, "Thermal        : CPU %d C%s, cap %u MHz%s%s%s\r\n", P->CpuTemp,
             P->CpuTempValid ? "" : " (no reading)", g_Freq[P->ThermalCapIdx].Khz / 1000,
             P->Hot105 ? ", EMERGENCY 400 MHz" : "", P->ThermalFloorIdx ? ", cold: min 533 MHz" : "",
             (P->OcHot && InterlockedCompareExchange(&P->OcOn, 0, 0)) ? ", too warm for overclock" : "");
    T550Text(T, "Changes        : %u, failures %u\r\n", P->Transitions, P->Failures);
    T550Text(T, "Boost          : full speed for touches %u s, high speed for animations %u s, %u times at once%s\r\n",
             (ULONG)(P->TouchTimeUs / 1000000), (ULONG)(P->PictureTimeUs / 1000000), P->Kicks, P->BoostReg != NULL ? "" : " (not connected)");
    for (i = 0; i < NFREQ; i++) {
        total += P->TimeInIdxUs[i];
    }
    T550Text(T, "Time at speed  :");
    for (i = 0; i < NFREQ; i++) {
        ULONG pct = total ? (ULONG)((P->TimeInIdxUs[i] * 100) / total) : 0;

        if (i >= IDX_OC_FIRST && P->TimeInIdxUs[i] == 0 && GovTopIdx(P) < i) {
            continue;       /* overclock speeds only when used or allowed */
        }
        T550Text(T, " %u:%u%%", g_Freq[i].Khz / 1000, pct);
    }
    T550Text(T, "\r\n");
}
