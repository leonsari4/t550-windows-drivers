/*
 * t550ioctl.h - interface shared by the SM-T550 Windows drivers and the
 * user-mode tools (t550info.exe, the installer).
 *
 * Every T550 driver registers one device interface.  IOCTL_T550_GET_STATUS
 * returns a NUL-terminated ASCII text report; IOCTL_T550_SET_VALUE changes
 * one driver setting (Key/Value pairs listed below).
 */
#ifndef T550IOCTL_H
#define T550IOCTL_H

/* {fa6a8732-895e-42f6-a4db-13899684eb46} CPU speed / platform */
DEFINE_GUID(GUID_T550_PLAT,  0xfa6a8732, 0x895e, 0x42f6, 0xa4, 0xdb, 0x13, 0x89, 0x96, 0x84, 0xeb, 0x46);
/* {7f7d444f-a409-4c4d-bcaf-2d31c62c9b76} touchscreen */
DEFINE_GUID(GUID_T550_TOUCH, 0x7f7d444f, 0xa409, 0x4c4d, 0xbc, 0xaf, 0x2d, 0x31, 0xc6, 0x2c, 0x9b, 0x76);
/* {75972729-4e93-4c04-9861-d191c70464c1} buttons */
DEFINE_GUID(GUID_T550_KEYS,  0x75972729, 0x4e93, 0x4c04, 0x98, 0x61, 0xd1, 0x91, 0xc7, 0x04, 0x64, 0xc1);
/* {4fa12429-adf8-4135-9ce6-50c918457bb0} battery, charger, USB OTG power */
DEFINE_GUID(GUID_T550_BATT,  0x4fa12429, 0xadf8, 0x4135, 0x9c, 0xe6, 0x50, 0xc9, 0x18, 0x45, 0x7b, 0xb0);
/* {fa562f4f-cb29-4c0f-81b7-3af19fdcf5d9} accelerometer (rotation) */
DEFINE_GUID(GUID_T550_ACCEL, 0xfa562f4f, 0xcb29, 0x4c0f, 0x81, 0xb7, 0x3a, 0xf1, 0x9f, 0xdc, 0xf5, 0xd9);

#define T550_DEVICE_TYPE        0x8550

#define IOCTL_T550_GET_STATUS   CTL_CODE(T550_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_T550_SET_VALUE    CTL_CODE(T550_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* GPU test 2 (gpu.c): the app sends Qualcomm's a300 microcode files; T550_GPU_FW, then both files */
#define IOCTL_T550_GPU_RUN      CTL_CODE(T550_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * Button actions the drivers do not do themselves (t550keys, t550touch): the T550 service keeps one of these
 * pending on each driver; the driver completes it with a T550_BTN_EVENT when such a button is pressed.
 */
#define IOCTL_T550_BTN_WAIT     CTL_CODE(T550_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _T550_BTN_EVENT {
    unsigned long Button;       /* T550_BTN_* */
    unsigned long Action;       /* T550_ACT_* */
} T550_BTN_EVENT;

#define T550_STATUS_MAX         16384   /* largest status text, bytes */

typedef struct _T550_SET_VALUE {
    unsigned long Key;
    long          Value;
} T550_SET_VALUE;

/* microcode for IOCTL_T550_GPU_RUN: header, a300_pm4.fw, a300_pfp.fw (the driver checks size and CRC-32) */
#define T550_GPU_FW_MAGIC       0x55463347UL
#define T550_GPU_PM4_BYTES      9220
#define T550_GPU_PM4_CRC        0xE68E4D55UL
#define T550_GPU_PFP_BYTES      1156
#define T550_GPU_PFP_CRC        0x0181387EUL

typedef struct _T550_GPU_FW {
    unsigned long Magic;
    unsigned long Pm4Bytes;
    unsigned long PfpBytes;
    unsigned long Reserved;
} T550_GPU_FW;

/* Keys for the platform driver (t550plat) */
#define T550_KEY_PLAT_MODE      1   /* 0 auto (by load and the Windows power mode), 1 battery saver
                                       (max 800 MHz), 2 maximum (always top speed), 3 fixed speed */
#define T550_KEY_PLAT_MAXKHZ    2   /* user cap in kHz, 0 = no cap */
#define T550_KEY_PLAT_OC_KHZ    3   /* overclock: highest speed in kHz (1248000..1401600), 0 = off */
#define T550_KEY_PLAT_OC_UV     4   /* overclock: VDD_APC in microvolts (1250000..1400000) */
#define T550_KEY_PLAT_FIXED_KHZ 5   /* speed of the fixed mode in kHz */
#define T550_KEY_PLAT_WINMODE   6   /* Windows power mode (EFFECTIVE_POWER_MODE 0..6, -1 unknown),
                                       sent by the T550 service (t550info.exe /service) */
#define T550_KEY_PLAT_USB_FORCEFS 7 /* 1 = USB at full speed only (12 Mbit/s); 0 = high speed, full speed if it
                                     fails (setting 0 also starts the high-speed test again) */

#define T550_KEY_PLAT_MEMFAST   9   /* 1 = memory and system buses fast (default), 0 = as the boot loader left them */
#define T550_KEY_PLAT_MEMKHZ    50  /* memory clock in kHz while fast: 200000, 400000 (stock steps), 0 = highest (533 MHz) */
#define T550_KEY_PLAT_GPUTEST   8   /* 1 = run the GPU test now (gpu.c); the result is in the status text */

/* overclock limits (also checked by the driver) */
#define T550_OC_MIN_KHZ         1248000
#define T550_OC_MAX_KHZ         1401600
#define T550_OC_MIN_UV          1250000
#define T550_OC_MAX_UV          1400000

/* Keys for the buttons driver (t550keys) */
#define T550_KEY_KEYS_BRIGHTNESS 10 /* backlight level 1..255 */
#define T550_KEY_KEYS_SCREEN     11 /* 0 = screen off, 1 = on, 2 = lock Windows and screen off */
#define T550_KEY_KEYS_COVER      12 /* 1 = closing the cover turns the screen off */
#define T550_KEY_KEYS_POWERLOCK  13 /* 1 = lock Windows when closing the cover turns the screen off */

/* Keys for the battery driver (t550batt) */
#define T550_KEY_BATT_OTG        20 /* 0 = never power USB devices, 1 = automatic */
#define T550_KEY_BATT_CHARGE     21 /* 0 = leave the charger as it is (slow), 1 = by charger type, 2 = always fast */

/* Keys for the touchscreen driver (t550touch) */
#define T550_KEY_TOUCH_BACKKEY   40 /* what the Back touch key sends, T550_BACKKEY_* */
#define T550_BACKKEY_BACKSPACE   0  /* Backspace (the long left arrow key) */
#define T550_BACKKEY_ALT_LEFT    1  /* Alt + Left arrow: "back" in Explorer, browsers, Settings - default */
#define T550_BACKKEY_DEFAULT     T550_BACKKEY_ALT_LEFT
#define T550_BACKKEY_BROWSER     2  /* consumer AC Back (browser back key) */
#define T550_BACKKEY_ESCAPE      3  /* Escape */
#define T550_BACKKEY_NONE        4  /* nothing */
#define T550_BACKKEY_MAX         4

/*
 * What the buttons do.  SET_VALUE key = T550_KEY_BTN_ACT + T550_BTN_*, value = action: the kind in the upper
 * 16 bits.  0 = the button's normal job.  Recent and Back belong to t550touch, the others to t550keys.
 */
#define T550_KEY_BTN_ACT        60
#define T550_KEY_BTN_HOLDMS     70  /* power key "hold", 1000..4000 ms */
#define T550_KEY_BTN_LONGMS     71  /* power key "long hold", 5000..7000 ms, at least 500 ms before the forced restart */

#define T550_BTN_RECENT         0
#define T550_BTN_BACK           1
#define T550_BTN_HOME           2
#define T550_BTN_VOLUP          3
#define T550_BTN_VOLDN          4
#define T550_BTN_POWER          5   /* short press */
#define T550_BTN_HOLD           6   /* power key held T550_KEY_BTN_HOLDMS */
#define T550_BTN_LONG           7   /* power key held T550_KEY_BTN_LONGMS */
#define T550_BTN_COUNT          8

#define T550_ACT_KIND(a)        ((unsigned long)(a) >> 16)
#define T550_ACT_DEFAULT        0x00000UL
#define T550_ACT_NONE           0x10001UL   /* nothing */
#define T550_ACT_SCREEN         0x10002UL   /* screen off / on */
#define T550_ACT_LOCK           0x10003UL   /* lock Windows, screen off / on */
#define T550_ACT_KEYS(m, k)     (0x20000UL | ((unsigned long)(m) << 8) | (unsigned long)(k))  /* HID modifiers, key */
#define T550_ACT_MEDIA(u)       (0x30000UL | (unsigned long)(u))    /* HID consumer usage */
#define T550_ACT_SLIDE          0x40001UL   /* Windows' "slide to shut down" */
#define T550_ACT_SHUTDOWN       0x40002UL
#define T550_ACT_RESTART        0x40003UL
#define T550_ACT_RUN            0x40004UL   /* the user's program, file, folder or web page (registry, T550_BTN_REG) */
#define T550_BTN_REG            L"SOFTWARE\\T550\\Buttons"  /* HKLM: Target<n>, Args<n>, <n> = T550_BTN_* */

#define T550_BTN_HOLDMS_DEFAULT 1500
#define T550_BTN_LONGMS_DEFAULT 6000

/* the action behind "normal" */
static __inline unsigned long T550BtnNormal(unsigned long Button)
{
    switch (Button) {
    case T550_BTN_RECENT: return T550_ACT_KEYS(0x08, 0x2B);     /* Win + Tab: Task View */
    case T550_BTN_BACK:   return T550_ACT_KEYS(0x04, 0x50);     /* Alt + Left arrow */
    case T550_BTN_HOME:   return T550_ACT_KEYS(0x08, 0x00);     /* Windows key */
    case T550_BTN_VOLUP:  return T550_ACT_MEDIA(0xE9);
    case T550_BTN_VOLDN:  return T550_ACT_MEDIA(0xEA);
    case T550_BTN_POWER:  return T550_ACT_SCREEN;
    case T550_BTN_HOLD:   return T550_ACT_SLIDE;
    default:              return T550_ACT_NONE;
    }
}

static __inline int T550ActValid(unsigned long A)
{
    switch (T550_ACT_KIND(A)) {
    case 0: return A == T550_ACT_DEFAULT;
    case 1: return A >= T550_ACT_NONE && A <= T550_ACT_LOCK;
    case 2: return (A & 0xFFFF) != 0 && (A & 0xFF) <= 0x65;     /* the key report goes up to usage 101 */
    case 3: return (A & 0xFFFF) != 0 && (A & 0xFFFF) <= 0x3FF;
    case 4: return A >= T550_ACT_SLIDE && A <= T550_ACT_RUN;
    default: return 0;
    }
}

/*
 * The T550 screen driver (t550disp) and its way back.  Registry only (HKLM, DWORDs): a display driver has no
 * device interface of ours, and the first start happens before any program runs.
 */
#define T550_DISP_REG           L"SYSTEM\\CurrentControlSet\\Control\\T550Disp"
#define T550_DISP_LIVE          L"Live"         /* volatile subkey: what the driver reports, never on the SD card */
/* values: InstallBoot = boot the installer ran in; ArmedBoot = boot in which a start is not yet known to be good
   (0 = none); Confirmed = installed for good (up to 1.0.48: the user saw the picture); Blocked = T550_DISP_BLK_*, the driver does not start */
#define T550_DISP_BLK_NO        0
#define T550_DISP_BLK_GUARD     1   /* the last start ended within its first minute */
#define T550_DISP_BLK_USER      2   /* switched off by the user */
/* the GPU mode of the same driver (render.c), on after every installation.  Full = T550_FULL_*; a start that ends in
   its first minute switches it off (ArmedBoot).  FullTold = the user knows why it went off */
#define T550_DISP_LAST          L"FullLast"     /* stays on the SD card: the last numbers of the GPU mode */
#define T550_FULL_OFF           0
#define T550_FULL_ON            1
#define T550_FULL_BADSTART      2   /* the last start with it ended early */
#define T550_FULL_NOSTART       3   /* the driver itself could not start it */
/*
 * Graphics memory for the GPU mode: one contiguous block, which Windows only has free right after its start.  The
 * boot-start driver t550pep takes it when Full = 1 and keeps it; t550disp asks for it through this callback object
 * (ExNotifyCallback, Argument1 = T550_GPU_MEM with Size set by t550disp).
 */
#define T550_GPU_MEM_CALLBACK   L"\\Callback\\T550GpuMemory"
#ifdef _NTDDK_
typedef struct _T550_GPU_MEM {
    ULONG            Size;              /* of this structure */
    PVOID            Va;                /* write-combined; NULL = nobody answered */
    PHYSICAL_ADDRESS Pa;
    SIZE_T           Bytes;
} T550_GPU_MEM;
#endif

/*
 * The voltage for the graphics chip's 400 MHz, asked for by t550disp from t550plat (ExNotifyCallback at PASSIVE_LEVEL,
 * Argument1 = T550_GPU_SPEED).  t550disp raises the clock only after Ok, asks again every few seconds and lowers the
 * clock before it sends Want = 0.  t550plat calls Drop, and waits for it, before it stops itself.
 */
#define T550_GPU_SPEED_CALLBACK L"\\Callback\\T550GpuSpeed"
#ifdef _NTDDK_
typedef struct _T550_GPU_SPEED {
    ULONG   Size;                       /* of this structure */
    ULONG   Want;                       /* 1 = 400 MHz, 0 = no longer */
    VOID  (*Drop)(PVOID Context);       /* back to 266 MHz, at once */
    PVOID   Context;
    ULONG   Ok;                         /* answer: the voltage is there and nothing is too hot */
    LONG    DegC;                       /* answer: the hottest place of the chip */
} T550_GPU_SPEED;
#endif

/* Keys for the accelerometer driver (t550accel) */
#define T550_KEY_ACCEL_MOUNT     30 /* 0..7: axis mapping variant (see t550info) */

#define T550_PLAT_MODE_AUTO     0
#define T550_PLAT_MODE_SAVER    1
#define T550_PLAT_MODE_MAX      2
#define T550_PLAT_MODE_FIXED    3

#endif /* T550IOCTL_H */
