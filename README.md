# SM-T550 Windows drivers

Windows 10 ARM64 drivers for the **Samsung Galaxy Tab A 9.7 (SM-T550, Wi-Fi, MSM8916/APQ8016)**,
running Windows (for example from the SD card) through lk2nd and the
[T550 UEFI firmware](https://github.com/leonsari4/edk2-msm8916-t550/releases).

One installer, `T550-Drivers-Setup-<version>.exe`, installs every driver and the **T550 Drivers**
app (status and settings). Download it from [Releases](../../releases).

| Driver | What it does |
|---|---|
| `t550plat` | CPU speed follows the load like Android: 200 MHz to 1.2 GHz (1190 MHz, the stock top speed that Samsung calls 1.2 GHz), with the stock voltages and temperature limits. Switches on the rotation sensor's supply. Makes **Shut down** turn the tablet off. |
| `t550touch` | Touchscreen (10 fingers). Back key = Backspace by default (Alt + Left, browser Back, Escape or nothing in the app's settings); Recent key = Task View. |
| `t550keys` | Volume keys, Home = Windows key. The power key and the cover turn the screen off and on. |
| `t550batt` | Battery level and time left, charging like Android (4.30 V, Samsung's temperature rules), power for USB devices on an OTG adapter with hot-plug. |
| `t550accel` | Rotation sensor (automatic screen rotation). |
| `t550info` | The **T550 Drivers** app: overview (CPU speed graph, battery, USB, rotation, system, every driver's state), settings, and a report to copy or save. |

## Install

Needs:
- T550 UEFI firmware **v0.57-gt510wifi or newer** (it adds the devices these drivers attach to)
- Windows 10 ARM64, version 2004 or newer
- the right date on the tablet (the installer checks it; Windows refuses drivers whose certificate is not valid yet)

Steps:
1. Download the newest `T550-Drivers-Setup-<version>.exe` from [Releases](../../releases).
2. Run it on the tablet and press **Install** (or **Update**). An installed version is updated in place.
3. Restart when it asks.

The drivers are signed with a test certificate that each build creates, so the installer trusts
that certificate and turns on Windows test signing ("Test Mode" on the desktop).

## If something goes wrong

Hold **Volume Up** while Windows starts, from the Windows logo until the desktop: then no T550 driver
loads for that start. Holding it earlier, before the Windows logo, opens the firmware's boot menu instead.

A single driver can be switched off with the registry value
`HKLM\SYSTEM\CurrentControlSet\Services\<driver>\Parameters\Disable = 1`.

## Remove

Settings > Apps > **SM-T550 Drivers** > Uninstall, or run `T550-Drivers-Setup.exe /uninstall`.

## Building

GitHub Actions ([`.github/workflows/drivers.yml`](.github/workflows/drivers.yml)) builds everything
on every push to `main`:
- KMDF drivers built with the Windows Driver Kit for ARM64 (KMDF 1.15 or newer, up to 1.31 for Windows 10 2004)
- catalogs signed with a test certificate made for that build (valid from 2015, because a tablet without network time can have a wrong clock)
- `t550info.exe` and the installer, which embeds every file

The version is `1.0.<run number + 5>.0` for the drivers, the app and the installer alike.
Versions 1.0.2 to 1.0.5 were built in
[edk2-msm8916-t550](https://github.com/leonsari4/edk2-msm8916-t550) (`windows-drivers/`) before
the drivers moved here; their tags point at the same source.

| Folder | Contents |
|---|---|
| `common/` | shared code: MMIO and GPIO access, SPMI (PMIC), bit-banged I2C, logging, IOCTLs, HID definitions |
| `t550plat/` | CPU speed (DVFS, governor, temperature), RPM channel, PMIC power-off, USB status |
| `t550touch/` | Atmel maXTouch mXT1664T touchscreen and touch keys (HID through VHF) |
| `t550keys/` | Volume keys, Home key, power key, cover (Hall sensor), LP8558 backlight |
| `t550batt/` | MAX77849 fuel gauge, charger and MUIC; Windows battery; OTG power |
| `t550accel/` | LIS2HH12 accelerometer for screen rotation |
| `tools/` | `t550info.c` (app), `setup.c` (installer), icon, resources, build script |

## Not included yet

Wi-Fi, Bluetooth, sound, a real display driver (smooth and automatic brightness), faster SD card, GPU.
