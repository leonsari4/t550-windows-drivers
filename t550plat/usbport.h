/*
 * usbport.h - PORTSC bits of the ChipIdea USB controller, and when the port
 * watch in driver.c may change the "full speed only" bit (PFSC).
 * No other dependency, so the rule can be tested on a PC.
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

#endif /* USBPORT_H */
