/*
 * bbi2c.c - bit-banged I2C master on TLMM GPIOs.
 *
 * Port of Msm8916Pkg/Library/GpioI2cLib (proven on the T550 with the
 * maXTouch and the MAX77849).  Both lines are open drain: the output latch
 * stays 0, driving low = output enable on, releasing = output enable off
 * (the pull-up makes the high level).  A slave may stretch SCL; every
 * release waits for the line to read high, with a timeout.
 *
 * The CFG register values for "released" and "driven low" are computed once
 * in T550I2cInit, so each line change is one register write.
 */
#include "t550hw.h"

#define I2C_STRETCH_TIMEOUT_US  5000
#define I2C_RISE_TIMEOUT_US     1000

static __forceinline VOID SdaLow(PT550_I2C b)     { T550Wr(b->Tlmm, TLMM_CFG(b->Sda), b->SdaCfgOut); }
static __forceinline VOID SdaRelease(PT550_I2C b) { T550Wr(b->Tlmm, TLMM_CFG(b->Sda), b->SdaCfgIn); }
static __forceinline VOID SclLow(PT550_I2C b)     { T550Wr(b->Tlmm, TLMM_CFG(b->Scl), b->SclCfgOut); }
static __forceinline VOID SclRelease(PT550_I2C b) { T550Wr(b->Tlmm, TLMM_CFG(b->Scl), b->SclCfgIn); }
static __forceinline ULONG SdaGet(PT550_I2C b)    { return T550TlmmGet(b->Tlmm, b->Sda); }
static __forceinline ULONG SclGet(PT550_I2C b)    { return T550TlmmGet(b->Tlmm, b->Scl); }

/*
 * KeStallExecutionProcessor binds the thread to its processor first and lets it go afterwards: measured on the T550, a bit
 * took 14 us instead of the 6 us that were asked for, and one place of a finger 2.8 ms. The processor's own timer
 * (19.2 MHz, the same for all cores) can be read directly.
 */
#ifndef T550_TICKS                      /* the test on the PC has its own */
#if defined(_M_ARM64)
#define T550_SETTLE()   __dsb(_ARM64_BARRIER_SY)     /* the write to the pin has left the processor */
#define T550_TICKS()    (__isb(_ARM64_BARRIER_SY), (ULONGLONG)_ReadStatusReg(ARM64_CNTVCT))
#else
#define T550_SETTLE()   ((void)0)
#define T550_TICKS()    0ULL
#endif
#endif

static __forceinline VOID Ticks(ULONG n)
{
    ULONGLONG t;

    T550_SETTLE();
    t = T550_TICKS();
    while (T550_TICKS() - t < n) {
        YieldProcessor();
    }
}

/* the low time has two parts: the data line changes between them. The high time is one part */
static __forceinline VOID Half(PT550_I2C b)       { if (b->Low != 0) { Ticks(b->Low); } else { KeStallExecutionProcessor(b->HalfUs); } }
static __forceinline VOID High(PT550_I2C b)       { if (b->Low != 0) { Ticks(b->High); } else { KeStallExecutionProcessor(b->HalfUs); } }

static NTSTATUS WaitHigh(PT550_I2C b, ULONG Gpio, ULONG TimeoutUs)
{
    ULONG t = TimeoutUs, quick = b->Low != 0 ? 40 : 0;

    while (!T550TlmmGet(b->Tlmm, Gpio)) {
        if (quick != 0) {               /* a line that nobody holds is up within 0.3 us */
            quick--;
            continue;
        }
        if (t-- == 0) {
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(1);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS SclHigh(PT550_I2C b)
{
    SclRelease(b);
    return WaitHigh(b, b->Scl, I2C_STRETCH_TIMEOUT_US);
}

static NTSTATUS Start(PT550_I2C b)
{
    NTSTATUS s;

    /* idle -> START: SDA falls while SCL is high */
    SdaRelease(b);
    s = WaitHigh(b, b->Sda, I2C_RISE_TIMEOUT_US);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    if (b->Low != 0) {
        Half(b);                        /* the second part of the low time, if this START follows a byte */
    }
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    High(b);
    SdaLow(b);
    High(b);
    SclLow(b);
    Half(b);
    return STATUS_SUCCESS;
}

static VOID Stop(PT550_I2C b)
{
    /* STOP: SDA rises while SCL is high */
    SdaLow(b);
    Half(b);
    (VOID)SclHigh(b);
    High(b);
    SdaRelease(b);
    (VOID)WaitHigh(b, b->Sda, I2C_RISE_TIMEOUT_US);
    Half(b);
    Half(b);
}

static NTSTATUS WriteByte(PT550_I2C b, UCHAR Byte)
{
    NTSTATUS s;
    LONG     bit;
    ULONG    nack;

    for (bit = 7; bit >= 0; bit--) {
        if (Byte & (1u << bit)) {
            SdaRelease(b);
        } else {
            SdaLow(b);
        }
        Half(b);
        s = SclHigh(b);
        if (!NT_SUCCESS(s)) {
            return s;
        }
        High(b);
        SclLow(b);
        Half(b);
    }

    /* ACK bit: the slave pulls SDA low */
    SdaRelease(b);
    Half(b);
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    High(b);
    nack = SdaGet(b);
    SclLow(b);
    Half(b);
    SdaRelease(b);
    return nack ? STATUS_DEVICE_DATA_ERROR : STATUS_SUCCESS;
}

static NTSTATUS ReadByte(PT550_I2C b, UCHAR *Byte, BOOLEAN Ack)
{
    NTSTATUS s;
    ULONG    bit;
    UCHAR    v = 0;

    SdaRelease(b);
    for (bit = 0; bit < 8; bit++) {
        Half(b);
        s = SclHigh(b);
        if (!NT_SUCCESS(s)) {
            return s;
        }
        High(b);
        v = (UCHAR)((v << 1) | (SdaGet(b) ? 1 : 0));
        SclLow(b);
        Half(b);
    }

    /* master ACK (low) or NACK (released) */
    if (Ack) {
        SdaLow(b);
    } else {
        SdaRelease(b);
    }
    Half(b);
    s = SclHigh(b);
    if (!NT_SUCCESS(s)) {
        return s;
    }
    High(b);
    SclLow(b);
    Half(b);
    SdaRelease(b);
    *Byte = v;
    return STATUS_SUCCESS;
}

VOID T550I2cRecover(PT550_I2C b)
{
    ULONG n;

    SdaRelease(b);
    SclRelease(b);
    Half(b);
    /* A slave holding SDA low is clocked out with up to nine pulses. */
    for (n = 0; n < 9 && !SdaGet(b); n++) {
        SclLow(b);
        Half(b);
        if (!NT_SUCCESS(SclHigh(b))) {
            break;
        }
        Half(b);
    }
    Stop(b);
    b->Recoveries++;
}

VOID T550I2cInit(PT550_I2C b, PT550_MMIO Tlmm, ULONG Sda, ULONG Scl, ULONG HalfUs)
{
    ULONG cfg;

    RtlZeroMemory(b, sizeof(*b));
    b->Tlmm = Tlmm;
    b->Sda = Sda;
    b->Scl = Scl;
    b->HalfUs = HalfUs ? HalfUs : 1;

    /* GPIO function, 2 mA, pull-up, input (released), output latch 0 */
    T550TlmmSetOut(Tlmm, Sda, 0);
    T550TlmmSetOut(Tlmm, Scl, 0);
    T550TlmmConfig(Tlmm, Sda, 0, TLMM_PULL_UP, 2, FALSE);
    T550TlmmConfig(Tlmm, Scl, 0, TLMM_PULL_UP, 2, FALSE);

    cfg = T550Rd(Tlmm, TLMM_CFG(Sda)) & ~TLMM_CFG_OE;
    b->SdaCfgIn = cfg;
    b->SdaCfgOut = cfg | TLMM_CFG_OE;
    cfg = T550Rd(Tlmm, TLMM_CFG(Scl)) & ~TLMM_CFG_OE;
    b->SclCfgIn = cfg;
    b->SclCfgOut = cfg | TLMM_CFG_OE;

    T550I2cRecover(b);
    b->Recoveries = 0;
}

/* the time until a released line reads high, in ticks; an interruption only makes it longer, so the shortest of eight counts */
static ULONG RiseTicks(PT550_I2C b, BOOLEAN Clock, ULONG Limit)
{
    ULONG best = Limit, n;

    for (n = 0; n < 8; n++) {
        ULONGLONG t;
        ULONG     d;

        SclLow(b);                      /* with the clock line low no chip takes the data line for a START */
        KeStallExecutionProcessor(2);
        SdaLow(b);
        KeStallExecutionProcessor(5);
        if (Clock) {
            SdaRelease(b);
            KeStallExecutionProcessor(5);
            t = T550_TICKS();
            SclRelease(b);
        } else {
            t = T550_TICKS();
            SdaRelease(b);
        }
        while (!(Clock ? SclGet(b) : SdaGet(b)) && T550_TICKS() - t < Limit) {
        }
        d = (ULONG)min(T550_TICKS() - t, (ULONGLONG)Limit);
        best = min(best, d);
        KeStallExecutionProcessor(5);
        SclRelease(b);
        KeStallExecutionProcessor(5);
    }
    return best;
}

/*
 * Exact timing from now on. The speed of the processor's timer is measured against Windows' clock (0.5 ms), and how long the
 * lines need to come up: if one of them gives nonsense, everything stays as it was. FALSE = as it was.
 */
BOOLEAN T550I2cFast(PT550_I2C b, ULONG LowNs, ULONG HighNs)
{
    ULONGLONG us, ticks, perMs;
    ULONG     rise;

    b->Low = b->High = b->RiseNs = b->BitNs = 0;
    if (LowNs == 0) {
        return FALSE;
    }
    us = T550NowUs();
    ticks = T550_TICKS();
    KeStallExecutionProcessor(500);
    ticks = T550_TICKS() - ticks;
    us = T550NowUs() - us;
    if (us < 400 || us > 100000 || ticks == 0) {
        return FALSE;
    }
    perMs = ticks * 1000 / us;
    if (perMs < 1000 || perMs > 4000000) {          /* 1 MHz .. 4 GHz */
        return FALSE;
    }
    rise = RiseTicks(b, FALSE, (ULONG)(perMs / 100));                   /* 10 us at most */
    rise = max(rise, RiseTicks(b, TRUE, (ULONG)(perMs / 100)));
    b->RiseNs = (ULONG)((ULONGLONG)rise * 1000000 / perMs);
    if (b->RiseNs > 1500) {             /* no resistors that are worth the name */
        return FALSE;
    }
    LowNs = max(LowNs / 2, b->RiseNs + 250);        /* the data line has to be up well before the clock line */
    b->High = (ULONG)((perMs * HighNs + 999999) / 1000000) + 1;
    b->Low = (ULONG)((perMs * LowNs + 999999) / 1000000) + 1;
    b->BitNs = (ULONG)((ULONGLONG)(2 * b->Low + b->High) * 1000000 / perMs);
    return TRUE;
}

static NTSTATUS XferOnce(PT550_I2C b, UCHAR Addr, const UCHAR *Wr, ULONG WrLen, UCHAR *Rd, ULONG RdLen)
{
    NTSTATUS s;
    ULONG    i;

    s = Start(b);
    if (!NT_SUCCESS(s)) {
        goto out;
    }
    if (WrLen != 0) {
        s = WriteByte(b, (UCHAR)(Addr << 1));
        if (!NT_SUCCESS(s)) {
            goto out;
        }
        for (i = 0; i < WrLen; i++) {
            s = WriteByte(b, Wr[i]);
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
        if (RdLen != 0) {
            /* repeated START: SDA must be high before SCL rises again */
            s = Start(b);
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
    }
    if (RdLen != 0) {
        s = WriteByte(b, (UCHAR)((Addr << 1) | 1));
        if (!NT_SUCCESS(s)) {
            goto out;
        }
        for (i = 0; i < RdLen; i++) {
            s = ReadByte(b, &Rd[i], (BOOLEAN)(i + 1 < RdLen));
            if (!NT_SUCCESS(s)) {
                goto out;
            }
        }
    }
out:
    Stop(b);
    return s;
}

NTSTATUS T550I2cXfer(PT550_I2C b, UCHAR Addr, const UCHAR *Wr, ULONG WrLen, UCHAR *Rd, ULONG RdLen)
{
    NTSTATUS s;

    b->Transfers++;
    s = XferOnce(b, Addr, Wr, WrLen, Rd, RdLen);

    /*
     * Some PMIC-style slaves do not decode a repeated START and only answer
     * a register read if the write phase ends with a STOP: retry those as
     * two separate bus cycles (same as the UEFI GpioI2cLib).
     */
    if (!NT_SUCCESS(s) && WrLen != 0 && RdLen != 0) {
        s = XferOnce(b, Addr, Wr, WrLen, NULL, 0);
        if (NT_SUCCESS(s)) {
            KeStallExecutionProcessor(100);
            s = XferOnce(b, Addr, NULL, 0, Rd, RdLen);
        }
    }
    if (!NT_SUCCESS(s)) {
        b->Errors++;
        b->LastError = s;
        T550I2cRecover(b);
    }
    return s;
}

NTSTATUS T550I2cRead8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR *Val)
{
    return T550I2cXfer(b, Addr, &Reg, 1, Val, 1);
}

NTSTATUS T550I2cWrite8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR Val)
{
    UCHAR buf[2];

    buf[0] = Reg;
    buf[1] = Val;
    return T550I2cXfer(b, Addr, buf, 2, NULL, 0);
}

NTSTATUS T550I2cUpdate8(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR Mask, UCHAR Val)
{
    UCHAR    v;
    NTSTATUS s = T550I2cRead8(b, Addr, Reg, &v);

    if (!NT_SUCCESS(s)) {
        return s;
    }
    v = (UCHAR)((v & ~Mask) | (Val & Mask));
    return T550I2cWrite8(b, Addr, Reg, v);
}

NTSTATUS T550I2cReadBlock(PT550_I2C b, UCHAR Addr, UCHAR Reg, UCHAR *Buf, ULONG Len)
{
    return T550I2cXfer(b, Addr, &Reg, 1, Buf, Len);
}
