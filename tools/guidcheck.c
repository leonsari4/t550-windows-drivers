/*
 * guidcheck.c - CI check, built for the build machine and run there:
 * the power setting GUIDs t550plat uses (t550plat\powerguids.h) must be
 * byte-for-byte the ones in the Windows SDK. Exit code 0 = all equal.
 */
#include <initguid.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "..\t550plat\powerguids.h"

typedef struct {
    const char *Name;
    const GUID *Ours;
    const GUID *Sdk;
} PAIR;

int main(void)
{
    static const PAIR pairs[] = {
        { "GUID_POWERSCHEME_PERSONALITY", &T550_GUID_POWERSCHEME_PERSONALITY, &GUID_POWERSCHEME_PERSONALITY },
        { "GUID_MIN_POWER_SAVINGS", &T550_GUID_MIN_POWER_SAVINGS, &GUID_MIN_POWER_SAVINGS },
        { "GUID_MAX_POWER_SAVINGS", &T550_GUID_MAX_POWER_SAVINGS, &GUID_MAX_POWER_SAVINGS },
        { "GUID_TYPICAL_POWER_SAVINGS", &T550_GUID_TYPICAL_POWER_SAVINGS, &GUID_TYPICAL_POWER_SAVINGS },
        { "GUID_PROCESSOR_THROTTLE_MAXIMUM", &T550_GUID_PROCESSOR_THROTTLE_MAXIMUM, &GUID_PROCESSOR_THROTTLE_MAXIMUM },
        { "GUID_PROCESSOR_THROTTLE_MINIMUM", &T550_GUID_PROCESSOR_THROTTLE_MINIMUM, &GUID_PROCESSOR_THROTTLE_MINIMUM },
        { "GUID_POWER_SAVING_STATUS", &T550_GUID_POWER_SAVING_STATUS, &GUID_POWER_SAVING_STATUS },
    };
    int bad = 0;
    size_t i;

    for (i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        int same = memcmp(pairs[i].Ours, pairs[i].Sdk, sizeof(GUID)) == 0;

        printf("%-34s %s\n", pairs[i].Name, same ? "matches the SDK" : "DIFFERENT FROM THE SDK");
        bad += !same;
    }
    return bad ? 1 : 0;
}
