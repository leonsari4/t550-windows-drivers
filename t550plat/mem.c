/*
 * mem.c - fast memory: after the start the memory and the two system buses run at the boot loader's slow speed until
 * somebody asks the RPM for more.  1.0.34 measured on the tablet: GPU screen fill 5 x, copy 7 x faster afterwards.
 *
 * The requests are the ones every Linux makes at its start (clk-smd-rpm.c: clk_smd_rpm_handoff for all bus clocks,
 * then clk_smd_rpm_enable_scaling), in that order: scaling without a request for every bus could slow the display
 * and the SD card down.  They hold until Windows restarts; there is no way back in between.
 *
 * Crash guard: Parameters\MemArmed is 1 on disk from just before the requests until Windows has run 90 s with them.
 * Found at a start, it means that the last session died in that time: then the memory stays slow until the user
 * switches the setting on again.  The requests are made 10 s after the start, when the registry can be flushed.
 */
#include "plat.h"

#define MEM_WAIT_US         10000000ULL
#define MEM_PROVEN_US       90000000ULL
#define KHZ_MAX             0x7FFFFFFF  /* INT_MAX, as clk_smd_rpm_handoff */

static BOOLEAN MemOne(PPLAT P, ULONG Set, ULONG Type, ULONG Id, ULONG Key, ULONG Value)
{
    RPM_KVP  kv;
    NTSTATUS s;

    kv.Key = Key;
    kv.Value = Value;
    s = RpmVoteSet(P, Set, Type, Id, &kv, 1);
    if (!NT_SUCCESS(s)) {
        T550Log(&P->Log, "memory speed: request %08x/%u set %u refused (0x%08x)", Type, Id, Set, s);
    }
    return NT_SUCCESS(s);
}

/* the chosen memory clock; only once scaling is on, P->Lock held.  The two system buses stay at their maximum. */
static BOOLEAN MemClock(PPLAT P)
{
    ULONG khz = P->MemKhz != 0 ? P->MemKhz : KHZ_MAX;

    return MemOne(P, 0, RPM_TYPE_MEM_CLK, 0, RPM_KEY_KHZ, khz) && MemOne(P, 1, RPM_TYPE_MEM_CLK, 0, RPM_KEY_KHZ, khz);
}

/* all requests; NULL = the memory is fast now, else what went wrong.  Not with P->Lock held. */
const CHAR *MemRequest(PPLAT P)
{
    static const struct { ULONG Type, Id; } bus[3] = {{RPM_TYPE_MEM_CLK, 0}, {RPM_TYPE_BUS_CLK, 0}, {RPM_TYPE_BUS_CLK, 1}};
    const CHAR *bad = NULL;
    ULONG       i;

    KeAcquireGuardedMutex(&P->Lock);
    if (!P->Rpm.Ready) {
        bad = "no connection to the power controller";
    }
    for (i = 0; i < 3 && bad == NULL; i++) {
        if (!MemOne(P, 0, bus[i].Type, bus[i].Id, RPM_KEY_KHZ, KHZ_MAX) ||
            !MemOne(P, 1, bus[i].Type, bus[i].Id, RPM_KEY_KHZ, KHZ_MAX)) {
            bad = "the power controller refused a bus speed, scaling was not switched on";
        }
    }
    if (bad == NULL && (!MemOne(P, 1, RPM_TYPE_MISC_CLK, RPM_SCALING_ID, RPM_KEY_ENABLE, 1) ||
                        !MemOne(P, 0, RPM_TYPE_MISC_CLK, RPM_SCALING_ID, RPM_KEY_ENABLE, 1))) {
        bad = "the power controller refused to switch scaling on";
    }
    if (bad == NULL) {
        MemClock(P);
    }
    P->MemState = bad == NULL ? MEM_FAST : MEM_FAILED;
    P->MemWhy = bad;
    KeReleaseGuardedMutex(&P->Lock);
    return bad;
}

/* driver load, with the values from the registry */
VOID MemInit(PPLAT P, ULONG Want, ULONG Armed, ULONG CrashOff)
{
    P->MemWant = (Want != 0);
    P->MemState = MEM_OFF;
    if (Armed != 0) {
        PlatRegSetFlush(L"MemArmed", 0);
        if (Want != 0) {
            PlatRegSetFlush(L"MemCrashOff", 1);
            CrashOff = 1;
        }
    }
    if (Want != 0) {
        P->MemState = CrashOff != 0 ? MEM_CRASHED : MEM_WAITING;
    }
}

/* the device starts, or is back from sleep or hibernation (then the RPM may have forgotten the requests) */
VOID MemStart(PPLAT P)
{
    if (P->MemWant && P->MemState != MEM_CRASHED) {
        P->MemState = MEM_WAITING;
        P->MemAtUs = T550NowUs() + MEM_WAIT_US;
    }
}

/* governor thread, P->Lock not held (the registry must not be flushed under it) */
VOID MemTick(PPLAT P)
{
    if (P->MemClosing) {
        return;
    }
    if (P->MemState == MEM_WAITING && T550NowUs() >= P->MemAtUs) {
        PlatRegSetFlush(L"MemArmed", 1);
        P->MemArmed = TRUE;
        if (MemRequest(P) == NULL) {
            T550Log(&P->Log, "memory and system buses: fast");
        } else {
            P->MemArmed = FALSE;            /* nothing got faster: a crash now has another reason */
            PlatRegSetFlush(L"MemArmed", 0);
        }
        P->MemAtUs = T550NowUs() + MEM_PROVEN_US;
    } else if (P->MemArmed && P->MemState != MEM_WAITING && T550NowUs() >= P->MemAtUs) {
        P->MemArmed = FALSE;
        PlatRegSetFlush(L"MemArmed", 0);
    }
}

/* shut down, restart or driver update: an orderly end is no crash */
VOID MemClose(PPLAT P)
{
    P->MemClosing = TRUE;
    if (P->MemArmed) {
        P->MemArmed = FALSE;
        PlatRegSetFlush(L"MemArmed", 0);
    }
}

/* the setting in the app */
VOID MemSet(PPLAT P, BOOLEAN On)
{
    PlatRegSet(L"MemFast", On ? 1 : 0);
    PlatRegSetFlush(L"MemCrashOff", 0);
    P->MemWant = On;
    if (P->MemState == MEM_FAST) {
        return;                         /* off: from the next start of Windows on */
    }
    P->MemAtUs = T550NowUs();
    P->MemState = On ? MEM_WAITING : MEM_OFF;
}

/* the speed list in the app: 0 = highest, else kHz.  Works at once if the memory is fast already. */
VOID MemSetKhz(PPLAT P, ULONG Khz)
{
    PlatRegSetFlush(L"MemArmed", 1);        /* a new speed has to prove itself for 90 s as well */
    P->MemArmed = TRUE;
    P->MemAtUs = P->MemState == MEM_WAITING ? P->MemAtUs : T550NowUs() + MEM_PROVEN_US;
    PlatRegSet(L"MemKhz", Khz);
    KeAcquireGuardedMutex(&P->Lock);
    P->MemKhz = Khz;
    if (P->MemState == MEM_FAST) {
        (VOID)MemClock(P);
    }
    KeReleaseGuardedMutex(&P->Lock);
}

VOID MemStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *names[] = {"slow (switched off in the settings)", "slow, gets fast 10 seconds after the start",
                                  "FAST", "slow: ", "slow (SWITCHED OFF: Windows stopped working right after it got fast)"};

    CHAR khz[24] = "";

    if (P->MemState == MEM_FAST && P->MemKhz != 0) {
        (VOID)RtlStringCbPrintfA(khz, sizeof(khz), " (%u MHz chosen)", P->MemKhz / 1000);
    }
    T550Text(T, "Memory speed   : %s%s%s%s\r\n", names[P->MemState], khz,
             P->MemState == MEM_FAILED && P->MemWhy != NULL ? P->MemWhy : "",
             P->MemState == MEM_FAST && !P->MemWant ? ", slow after the next restart" : "");
}
