/*
 * usbport.h - the USB port rules of driver.c: PORTSC bits of the ChipIdea
 * USB controller, when the port watch may change the "full speed only" bit
 * (PFSC), and the automatic choice between high and full speed.
 * No other dependency, so the rules can be tested on a PC.
 */
#ifndef USBPORT_H
#define USBPORT_H

#define SC_CCS          0x00000001      /* device connected */
#define SC_CSC          0x00000002      /* write 1 to clear */
#define SC_PE           0x00000004      /* port enabled */
#define SC_PEC          0x00000008      /* write 1 to clear */
#define SC_OCC          0x00000020      /* write 1 to clear */
#define SC_FPR          0x00000040      /* resume */
#define SC_SUSP         0x00000080
#define SC_PR           0x00000100      /* reset */
#define SC_LS_MASK      0x00000C00
#define SC_PHCD         0x00800000      /* PHY in low power */
#define SC_PFSC         0x01000000      /* force full speed: no chirp */
#define SC_W1C          (SC_CSC | SC_PEC | SC_OCC)
#define SC_LINE(Sc)     (((Sc) >> 10) & 3)      /* 0 SE0, 1 K (low speed idle), 2 J (full speed idle) */
#define SC_SPEED(Sc)    (((Sc) >> 26) & 3)      /* 0 full, 1 low, 2 high */

/*
 * PFSC only matters during a port reset, so it must be set before one:
 *  - while nothing is plugged in.  Windows stops the controller then
 *    (USBCMD.RS = 0), so RS must not be required: 1.0.7 did, and the bit
 *    was never set;
 *  - while a device is connected but not enabled, i.e. between two reset
 *    attempts, in case a controller reset cleared the bit.
 * Never during a reset or resume, on an enabled or suspended port, while
 * the PHY clock is off, or outside host mode.
 */
static __inline int UsbFsMayWrite(unsigned long UsbMode, unsigned long Sc)
{
    return (UsbMode & 3) == 3 && (Sc & (SC_PE | SC_FPR | SC_SUSP | SC_PR | SC_PHCD)) == 0;
}

/*
 * PHY settings to try for high speed (ULPI registers 0x80..0x83, Qualcomm's
 * "parameter override" registers of the Synopsys 28 nm PHY).
 *
 * The high-speed handshake works, but the link is lost again after at most
 * 64 ms.  A host finds out that a high-speed device was unplugged because
 * the amplitude on the line rises, so an amplitude that is too high looks
 * like an unplug.  Register 0x81, low 4 bits: transmit level (chip default
 * 3, Samsung F); 0x80: two thresholds of 3 bits (default 4 and 4), one of
 * them for this detection; 0x82 bits 5:4: pre-emphasis.
 * Only values these fields can have.  Which of them helps has to be found
 * on the tablet; 0 is Samsung's own setting.
 */
typedef struct _USB_PHY_SETTING {
    unsigned char Tune[4];
    const char   *Name;
} USB_PHY_SETTING;

#define USB_NSET        4
#define USB_SET_VERSION 1       /* change it with the table: old results are then forgotten */
static __inline const USB_PHY_SETTING *UsbPhySetting(int Set)
{
    static const USB_PHY_SETTING set[USB_NSET] = {
        {{0x44, 0x6F, 0x24, 0x13}, "Samsung"},
        {{0x44, 0x63, 0x24, 0x13}, "normal level"},
        {{0x77, 0x63, 0x24, 0x13}, "normal level, high thresholds"},
        {{0x77, 0x60, 0x04, 0x13}, "low level, high thresholds"}};

    return &set[Set];
}

/*
 * High speed or full speed.  One high-speed try per plug-in: if the link is
 * lost, the port is switched to full speed before Windows' next reset, so
 * the device works in the same plug-in.  The next plug-in tries the next
 * PHY setting; a setting that holds is kept, and when all have failed it
 * stays at full speed until the user asks for a new test.
 */
#define USB_HOLD_US     3000000ULL      /* high speed for this long = works */
#define USB_GONE_US     300000ULL       /* unplugged (a lost link comes back sooner) */
#define USB_LOST_US     10000ULL        /* not enabled for this long after a reset = lost */
#define USB_STEADY_US   60000000ULL     /* a good link forgets old drops after this */
#define USB_MAX_DROPS   3               /* a setting that held, then dropped this often, is given up */

#define USB_EV_PLUG     0x01
#define USB_EV_UNPLUG   0x02
#define USB_EV_HS_LOST  0x04
#define USB_EV_HS_OK    0x08
#define USB_EV_SAVE     0x10    /* Failed or Good changed */

typedef struct _USB_SPEED {
    int                ForceFs;         /* user setting: full speed only */
    int                Active;          /* setting the PHY has now, -1 = unknown */
    unsigned long      Failed;          /* bit n: setting n lost the high-speed link */
    int                Good;            /* setting that held, -1 = none yet */
    int                Drops;           /* link losses of the good setting */
    /* this plug-in */
    int                Started;
    int                Plugged;
    int                Fallback;        /* full speed until it is unplugged */
    int                WasHs;           /* enabled at high speed since the last reset */
    int                Held;            /* high speed held for USB_HOLD_US */
    int                ResetSeen;
    unsigned long      HeldMs;          /* how long the last high-speed link was seen */
    unsigned long long EmptyUs;         /* nothing connected since (0 = connected) */
    unsigned long long HsUs;            /* high speed since (0 = not now) */
    unsigned long long BadUs;           /* connected but not enabled since (0 = fine) */
} USB_SPEED;

static __inline void UsbSpeedInit(USB_SPEED *S, int ForceFs, unsigned long Failed, int Good)
{
    S->ForceFs = ForceFs;
    S->Active = -1;
    S->Failed = Failed & ((1UL << USB_NSET) - 1);
    S->Good = (Good >= 0 && Good < USB_NSET) ? Good : -1;
    S->Drops = 0;
    S->Started = S->Plugged = S->Fallback = S->WasHs = S->Held = S->ResetSeen = 0;
    S->HeldMs = 0;
    S->EmptyUs = S->HsUs = S->BadUs = 0;
}

/* forget all results: test again */
static __inline void UsbSpeedForget(USB_SPEED *S)
{
    S->Failed = 0;
    S->Good = -1;
    S->Drops = 0;
}

/* PHY setting for the next plug-in */
static __inline int UsbSpeedNext(const USB_SPEED *S)
{
    int i;

    if (S->ForceFs) {
        return 0;
    }
    if (S->Good >= 0) {
        return S->Good;
    }
    for (i = 0; i < USB_NSET; i++) {
        if ((S->Failed & (1UL << i)) == 0) {
            return i;
        }
    }
    return 0;
}

/* must the port stay at full speed? */
static __inline int UsbSpeedWantFs(const USB_SPEED *S)
{
    return S->ForceFs || S->Fallback || S->Active < 0 ||
           (S->Active != S->Good && (S->Failed & (1UL << S->Active)) != 0);
}

/* one look at PORTSC; returns USB_EV_* */
static __inline int UsbSpeedStep(USB_SPEED *S, unsigned long Sc, unsigned long long NowUs)
{
    int ev = 0;

    if (!S->Started) {
        S->Started = 1;
        if (Sc & SC_CCS) {
            /* there before this driver: no test now; if it did not work so far, full speed */
            S->Plugged = 1;
            S->Fallback = (Sc & (SC_PE | SC_PR)) == 0;
        }
    }
    if ((Sc & SC_CCS) == 0) {
        S->BadUs = 0;
        S->HsUs = 0;
        if (S->EmptyUs == 0) {
            S->EmptyUs = NowUs;
        }
        if (S->Plugged && NowUs - S->EmptyUs >= USB_GONE_US) {
            S->Plugged = S->Fallback = S->WasHs = S->Held = S->ResetSeen = 0;
            ev |= USB_EV_UNPLUG;
        }
        return ev;
    }
    S->EmptyUs = 0;
    if (!S->Plugged) {
        S->Plugged = 1;
        S->HeldMs = 0;
        ev |= USB_EV_PLUG;
    }
    if (Sc & SC_PR) {
        S->ResetSeen = 1;
        S->WasHs = 0;
        S->HsUs = 0;
        S->BadUs = 0;
        return ev;
    }
    if (Sc & SC_PE) {
        S->BadUs = 0;
        if (SC_SPEED(Sc) != 2) {
            S->HsUs = 0;
            S->WasHs = S->ResetSeen = 0;        /* full or low speed works: nothing to judge */
            return ev;
        }
        S->WasHs = 1;
        if (S->HsUs == 0) {
            S->HsUs = NowUs;
        }
        S->HeldMs = (unsigned long)((NowUs - S->HsUs) / 1000);
        if (!S->Held && NowUs - S->HsUs >= USB_HOLD_US) {
            S->Held = 1;
            ev |= USB_EV_HS_OK;
            if (S->Active >= 0 && (S->Good != S->Active || (S->Failed & (1UL << S->Active)) != 0)) {
                S->Good = S->Active;
                S->Drops = 0;
                S->Failed &= ~(1UL << S->Active);
                ev |= USB_EV_SAVE;
            }
        }
        if (S->Drops != 0 && NowUs - S->HsUs >= USB_STEADY_US) {
            S->Drops = 0;
        }
        return ev;
    }
    /* connected, not enabled, not in reset */
    S->HsUs = 0;
    if (!S->WasHs && (!S->ResetSeen || (Sc & SC_PFSC) != 0 || SC_LINE(Sc) != 2)) {
        S->BadUs = 0;                           /* before the first reset, or not a high-speed try */
        return ev;
    }
    if (S->BadUs == 0) {
        S->BadUs = NowUs;
        return ev;
    }
    if (NowUs - S->BadUs < USB_LOST_US) {
        return ev;
    }
    S->WasHs = S->ResetSeen = 0;
    S->BadUs = 0;
    S->Held = 0;
    S->Fallback = 1;
    ev |= USB_EV_HS_LOST;
    if (S->Active >= 0) {
        if (S->Active == S->Good && ++S->Drops < USB_MAX_DROPS) {
            return ev;                          /* it did hold before: keep it for the next plug-in */
        }
        if (S->Active == S->Good) {
            S->Good = -1;
            S->Drops = 0;
        }
        S->Failed |= 1UL << S->Active;
        ev |= USB_EV_SAVE;
    }
    return ev;
}

/*
 * May the PHY be reset and given another setting?  Only with nothing
 * connected for a second and the controller stopped (Windows stops it when
 * the port is empty), never while the PHY clock is off.
 */
static __inline int UsbPhyMayWrite(const USB_SPEED *S, unsigned long Cmd, unsigned long UsbMode, unsigned long Sc,
                                   unsigned long long NowUs)
{
    return !S->Plugged && S->EmptyUs != 0 && NowUs - S->EmptyUs >= 1000000ULL && (Cmd & 1) == 0 &&
           (UsbMode & 3) == 3 && (Sc & (SC_CCS | SC_PE | SC_FPR | SC_SUSP | SC_PR | SC_PHCD)) == 0;
}

#endif /* USBPORT_H */
