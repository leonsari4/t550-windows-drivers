# SM-T550 Windows drivers

Windows 10 ARM64 drivers for the **Samsung Galaxy Tab A 9.7 (SM-T550, Wi-Fi, MSM8916/APQ8016)**,
running Windows (for example from the SD card) through lk2nd and the
[T550 UEFI firmware](https://github.com/leonsari4/edk2-msm8916-t550/releases).

One installer, `T550-Drivers-Setup-<version>.exe`, installs every driver and the **T550 Drivers**
app (status and settings). Download it from [Releases](../../releases).

| Driver | What it does |
|---|---|
| `t550plat` | CPU speed follows the load like Android: 200 MHz to 1.2 GHz (1190 MHz, the stock top speed that Samsung calls 1.2 GHz), with the stock voltages and temperature limits. Full speed at once when the screen is touched (Android's touch boost). Follows the Windows power mode (battery saver ... best performance). Optional [overclock](#overclock-at-your-own-risk) up to 1401.6 MHz at up to 1.40 V. Switches on the rotation sensor's supply. Makes **Shut down** turn the tablet off. USB: tries high speed (480 Mbit/s) and goes back to 12 Mbit/s by itself when the link does not hold. |
| `t550touch` | Touchscreen (10 fingers). In the GPU mode it gives Windows one place per picture of the screen, so that dragging and scrolling run evenly. Back key = Back (Alt + Left), Recent key = Task View, or any other action picked in the app. |
| `t550keys` | Volume keys, Home = Windows key. A short press of the power key and the cover turn the screen off and on; holding the power key opens "slide to shut down". Every button can get another action in the app: ready-made ones, a custom key combination, or a program, file or web page. |
| `t550batt` | Battery level and time left, charging like Android (4.30 V, Samsung's temperature rules), power for USB devices on an OTG adapter with hot-plug. |
| `t550accel` | Rotation sensor: the screen turns with the tablet (unless the rotation lock is on). Also reads the CM3323 light sensor for Windows (approximate lux). |
| `t550disp` | **Work in progress:** GPU driver for the Adreno 306 ("Qualcomm Adreno 306 T550"). In the GPU mode the graphics chip draws Windows' desktop and every program that uses Direct3D 11 up to feature level 9.3 or Direct3D 9 (shader model 3.0, not yet tested on the tablet): ARM64 programs and normal PC programs (x86). Pictures are swapped tear-free by the display unit. No OpenGL, video, DirectDraw or Direct3D 8 yet. T550 Drivers > Settings > Graphics has a small **3D test**. A start that ends within its first minute switches the GPU mode off. |
| `t550pep` | New, not yet tested on the tablet: processor power plug-in that tells Windows the real CPU speed, so that Task Manager can show it. It only reads the clock; `t550plat` still sets it. Needs firmware v0.59. |
| `t550info` | The **T550 Drivers** app: overview (CPU speed graph, load per core, battery, USB, rotation, system, every driver's state), settings with the overclock sliders, and a report to copy or save. Also the **T550 power mode helper** service (`t550info.exe /service`), which passes the Windows power mode to `t550plat`. |

## Install

Needs:
- T550 UEFI firmware **v0.58-gt510wifi or newer** (it marks the screen as built-in, which rotation needs; with v0.57 everything else works); the CPU speed in Task Manager needs **v0.59-gt510wifi**
- Windows 10 ARM64, version 2004 or newer
- the right date on the tablet (the installer checks it; Windows refuses drivers whose certificate is not valid yet)

Steps:
1. Download the newest `T550-Drivers-Setup-<version>.exe` from [Releases](../../releases).
2. Run it on the tablet. The first page lists every part (each driver and the T550 Drivers app) with a check box, plus
   **Select all** / **Deselect all**: untick what you do not want, then press **Install** (or **Update**). An installed
   version is updated in place; parts you left out before stay unticked.
3. Restart when it asks.

The drivers are signed with a test certificate that each build creates, so the installer trusts
that certificate and turns on Windows test signing ("Test Mode" on the desktop).

## Windows power modes

In the automatic speed mode the CPU speed follows the power mode slider (click the battery icon):

| Power mode slider | CPU speed |
|---|---|
| Battery saver | at most 800 MHz, slow to speed up |
| Better battery | at most 1094 MHz |
| Better performance (the default; "Balanced" in Windows 11) | up to the top speed, jumps to 998 MHz under load |
| Best performance | never below 800 MHz, jumps to the top speed under load |
| Game mode (a game in front) | never below 400 MHz, jumps to 1190 MHz under load |

The top speed is 1190 MHz, or the overclock speed when overclock is on. Battery saver also counts
when it switches on by itself, and so do the power plans Power saver (like Better battery) and High
performance (like Best performance) and the plan's "minimum / maximum processor state". Windows 10
tells only programs, not drivers, about the slider, so the installer adds the small
**T550 power mode helper** service for it.

## Overclock (at your own risk)

T550 Drivers > Settings > Processor > **Overclock** allows 1248, 1305.6, 1363.2 or 1401.6 MHz,
with a CPU voltage (VDD_APC) of 1.25 V to 1.40 V in 12.5 mV steps. Off by default. Above 1190 MHz
the chip runs outside Samsung's limits: Windows can freeze or crash, and the chip gets hotter and
wears faster.

- Overclock speeds start 30 s after the driver starts, and pause while the CPU is 70 °C or warmer (until it cools to 62 °C).
- If Windows does not shut down properly while overclocked (a crash, a freeze, holding the power key), overclock switches itself off at the next start.
- Overclock speeds never run below the stock top-speed voltage, and never above 1.40 V.
- All four cores share one clock and one voltage, so there is no per-core speed: the app shows the load per core.
- The app shows the real speed. Task Manager shows Windows' own value unless `t550pep` runs (firmware v0.59).

## If something goes wrong

Hold **Volume Up** while Windows starts, from the Windows logo until the desktop: then no T550 driver
loads for that start. Holding it earlier, before the Windows logo, opens the firmware's boot menu instead.

A single driver can be switched off with the registry value
`HKLM\SYSTEM\CurrentControlSet\Services\<driver>\Parameters\Disable = 1`.

## Remove

Settings > Apps > **SM-T550 Drivers** > Uninstall, or Control Panel > Programs and Features. The uninstaller
shows the same list with the installed parts: pick what to remove (Select all / Deselect all). Removing some parts
leaves the rest working; removing all of them also removes the certificate, the files, the Apps entry and the
T550 power mode helper service.

Command line: `T550-Drivers-Setup.exe [/uninstall] [/quiet] [/select:t550plat,t550touch,app]`.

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
| `t550plat/` | CPU speed (DVFS, governor, power modes, overclock, temperature), RPM channel, PMIC power-off, USB speed (`usb.c`, rules in `usbport.h`) |
| `t550touch/` | Atmel maXTouch mXT1664T touchscreen and touch keys (HID through VHF) |
| `t550keys/` | Volume keys, Home key, power key, cover (Hall sensor), LP8558 backlight |
| `t550batt/` | MAX77849 fuel gauge, charger and MUIC; Windows battery; OTG power |
| `t550accel/` | LIS2HH12 accelerometer for screen rotation, CM3323 light sensor |
| `t550disp/` | WDDM driver: screen, tear-free swaps, and the GPU mode (graphics memory, checked drawing jobs, Adreno 306 commands, tiles with depth and stencil test). `sim.c` is a simulated chip for tests and not part of a release |
| `t550um/` | Direct3D part (user mode): Direct3D 9 driver interface (Windows' Direct3D 11 reaches feature level 9.3 through it), translator from shader model 1.1 to 3.0 to the Adreno 306. Two builds: `t550um.dll` (ARM64) and `t550um32.dll` (x86) |
| `t550pep/` | Processor power plug-in (PEP): reports the CPU speed to Windows |
| `gpu/` | Microcode for the GPU test, from [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware). Copyright Qualcomm Technologies, under its own licence (`LICENSE.qcom.txt`): binary only, for devices with their chips |
| `tools/` | `t550info.c` (app and power mode helper), `setup.c` (installer), `guidcheck.c` (checks the power setting GUIDs against the Windows SDK during the build), icon, resources, build script |

## Not included yet

Wi-Fi, Bluetooth, sound, brightness by Windows' slider, faster SD card, OpenGL and video on the GPU.
