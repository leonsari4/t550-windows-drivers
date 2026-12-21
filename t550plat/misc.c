/*
 * misc.c - read-only status: the power chip's clock and the SD card slot's speed settings.  Nothing is written.
 *
 * Clock: PM8916 RTC at 0x6000 (stock device tree qpnp-rtc; register layout as Linux rtc-pm8xxx.c, pm8941): a 32-bit
 * seconds counter that runs while the tablet is off.  Android never sets it but keeps an offset; so does the
 * T550 service (t550info.c), which reads the "Clock chip" line.
 *
 * SD slot: SDC2 = SDHCI at 0x07864900 (stock device tree), its clock at GCC 0x01843004 (clock-gcc-8916.c).
 * The controller belongs to Microsoft's sdbus.sys and Windows runs from this card: only registers without side
 * effects are read, never the data port (0x20), and only while both of the slot's clocks run.
 */
#include "plat.h"

#define PMIC_RTC_BASE       0x006000
#define RTC_EN_CTL          0x46        /* bit 7: counting */
#define RTC_RDATA           0x48        /* 4 bytes, seconds, little endian */

#define GCC_SDC2_PHYS       0x01843000ULL
#define   SDC2_CFG          0x008
#define   SDC2_M            0x00C
#define   SDC2_N            0x010
#define   SDC2_APPS_CBCR    0x018       /* bit 31: clock is off */
#define   SDC2_AHB_CBCR     0x01C
#define SDC2_PHYS           0x07864000ULL
#define   SDHC              0x900       /* SD host standard registers from here */
#define PM8916_L12          0x14B00     /* SD card signal voltage (stock vdd-io-supply) */

BOOLEAN RtcRead(PPLAT P, ULONG *Seconds)
{
    ULONG prev = 0, v, n, i;
    UCHAR b;

    if (!P->Rtc.Open && !NT_SUCCESS(T550SpmiOpen(&P->Rtc, PMIC_RTC_BASE))) {
        return FALSE;
    }
    if (!NT_SUCCESS(T550SpmiRead(&P->Rtc, RTC_EN_CTL, &b)) || !(b & 0x80)) {
        return FALSE;
    }
    /* the bytes are read one by one while it counts: accept two whole readings at most 1 s apart */
    for (n = 0; n < 5; n++) {
        v = 0;
        for (i = 0; i < 4; i++) {
            if (!NT_SUCCESS(T550SpmiRead(&P->Rtc, (UCHAR)(RTC_RDATA + i), &b))) {
                return FALSE;
            }
            v |= (ULONG)b << (8 * i);
        }
        if (n != 0 && v - prev <= 1) {
            *Seconds = v;
            return TRUE;
        }
        prev = v;
    }
    return FALSE;
}

/* kHz of the slot's clock before the SD controller's own divider; 0 = unknown setting */
static ULONG SdSourceKhz(ULONG Cfg, ULONG M, ULONG N)
{
    ULONG src = (Cfg >> 8) & 7, div = Cfg & 0x1F, khz, n;

    khz = (src == 0) ? 19200 : (src == 1) ? 800000 : 0;
    if (div > 1) {
        khz = khz * 2 / (div + 1);
    }
    if (((Cfg >> 12) & 3) == 2) {       /* M/N divider on; the N register holds ~(N - M), 8 bits */
        M &= 0xFF;
        n = ((~N) & 0xFF) + M;
        khz = (n != 0) ? (ULONG)((ULONGLONG)khz * M / n) : 0;
    }
    return khz;
}

VOID MiscStatus(PPLAT P, T550_TEXT *T)
{
    static const CHAR *uhs[8] = {"SDR12", "SDR25", "SDR50", "SDR104", "DDR50", "?", "?", "?"};
    T550_MMIO        gcc = {0}, sd = {0};
    T550_SPMI_PERIPH l12 = {0};
    ULONG            sec, cfg, m, n, apps, ahb, khz, hc, clk, ctl2, div, uv = 0;

    if (RtcRead(P, &sec)) {
        T550Text(T, "Clock chip     : %u s, owner EE%u (0 = this processor, it may be set)\r\n", sec, P->Rtc.Owner);
    } else {
        T550Text(T, "Clock chip     : not running or not readable\r\n");
    }

    if (!NT_SUCCESS(T550MmioMap(&gcc, GCC_SDC2_PHYS, 0x1000))) {
        return;
    }
    cfg = T550Rd(&gcc, SDC2_CFG);
    m = T550Rd(&gcc, SDC2_M);
    n = T550Rd(&gcc, SDC2_N);
    apps = T550Rd(&gcc, SDC2_APPS_CBCR);
    ahb = T550Rd(&gcc, SDC2_AHB_CBCR);
    T550MmioUnmap(&gcc);
    khz = SdSourceKhz(cfg, m, n);
    if ((apps | ahb) & 0x80000000u) {
        T550Text(T, "SD slot        : clock off (%08x %08x)\r\n", apps, ahb);
        return;
    }
    if (!NT_SUCCESS(T550MmioMap(&sd, SDC2_PHYS, 0x1000))) {
        return;
    }
    hc = T550Rd(&sd, SDHC + 0x28);
    clk = T550Rd(&sd, SDHC + 0x2C);
    ctl2 = T550Rd(&sd, SDHC + 0x3C) >> 16;
    div = ((clk >> 8) & 0xFF) | ((clk & 0xC0) << 2);
    if (NT_SUCCESS(T550SpmiOpen(&l12, PM8916_L12))) {
        uv = PmicLdoUv(&l12, NULL);
        T550SpmiClose(&l12);
    }
    T550Text(T, "SD slot        : %u kHz (source %u kHz, divider %u), %u data lines, %s, signal %u mV\r\n",
             khz / (div ? 2 * div : 1), khz, div ? 2 * div : 1, (hc & 0x20) ? 8 : (hc & 2) ? 4 : 1,
             (ctl2 & 8) ? uhs[ctl2 & 7] : (hc & 4) ? "high speed" : "normal speed", uv / 1000);
    T550Text(T, "SD registers   : gcc %08x %08x %08x, host %08x clock %08x control2 %04x caps %08x %08x vendor %08x dll "
             "%08x %08x\r\n", cfg, m, n, hc, clk, ctl2, T550Rd(&sd, SDHC + 0x40), T550Rd(&sd, SDHC + 0x44),
             T550Rd(&sd, SDHC + 0x10C), T550Rd(&sd, SDHC + 0x100), T550Rd(&sd, SDHC + 0x108));
    T550MmioUnmap(&sd);
}
