SM-T550 Windows drivers
=======================

Drivers for Windows 10 ARM64 on the Samsung Galaxy Tab A 9.7 (SM-T550),
booted through lk2nd and the T550 UEFI firmware.

Needs: T550 UEFI firmware v0.58 or newer (with v0.57 everything except
rotation works). The CPU speed in Task Manager needs v0.59.
The drivers, the T550 Drivers app and the installer always have the same
version number (shown in the app and in Settings > Apps).


What the drivers do
-------------------
t550plat   CPU speed follows the load like Android: 200 MHz up to 1.2 GHz
           (1190 MHz - the stock top speed that Samsung calls 1.2 GHz),
           with the stock Samsung voltages for this chip; temperature
           protection (slows down at 80 C, 800 MHz at 85 C, 400 MHz at
           105 C). In the automatic mode it follows the Windows power
           mode slider (see "Windows power modes"). Optional overclock
           up to 1401.6 MHz (see "Overclock"). Also switches on the
           rotation sensor's power supply. "Shut down" turns the tablet
           off ("Restart" restarts it). USB: see "USB speed".
           The T550 Drivers app shows the changing speed; for Task
           Manager see t550pep.
t550touch  Touchscreen (10 fingers). The Back key goes back: it sends
           Alt + Left arrow (Back in Edge, Explorer, Settings and most
           apps). The Recent key opens Task View (Win+Tab). Both can do
           something else, see "Buttons".
t550keys   Volume Up / Down, Home = Windows key. A short press of the power
           key and closing the cover turn the screen (backlight) off and
           on again; holding the power key 1.5 seconds opens Windows'
           "slide to shut down". Other actions: see "Buttons". The
           screen also follows Windows' "turn off the screen after" setting.
           While you turned the screen off, touches are ignored.
t550batt   Battery percent, charging state and time left in the taskbar.
           Charging like on Android: up to 4.30 V, as fast as on Android
           with a Samsung or other wall charger, slowly (about 0.5 A) from
           a PC's USB port. Like Samsung's own software it charges only up
           to 4.10 V while the battery is hotter than 41 C or colder than
           15 C, and stops charging when it is hotter than 60 C or colder
           than -5 C. USB devices on an OTG adapter get power when the
           adapter is plugged in, also after Windows has started
           (hot-plug), and the power goes off when it is unplugged. If a
           USB device draws too much current, its power is switched off
           and on once; after a second overload it stays off until the
           adapter is unplugged.
t550accel  Rotation sensor: the screen turns with the tablet, unless the
           rotation lock in the action center is on.
           Also reads the light sensor for Windows (approximate lux). It
           does not change the brightness by itself yet.
t550disp   GPU driver, WORK IN PROGRESS. Replaces Microsoft's
           basic screen driver; without it the screen does not turn with
           the tablet. The GPU mode can be tried; see "GPU mode".
t550pep    New, not yet tested on the tablet: tells Windows the real CPU
           speed, so that Task Manager can show it. It only reads the
           clock; t550plat still sets it. Needs firmware v0.59. If a
           start with it does not end properly, it stays off at the next
           start.


The T550 Drivers app
--------------------
Start menu or desktop > "T550 Drivers" (t550info.exe, asks for
administrator rights).
  Overview   CPU speed graph, load of every core, battery, USB,
             rotation, screen, system information and the state of
             every driver.
  Settings   CPU speed mode, fixed speed and limit, overclock speed and
             voltage, brightness, screen off, cover, all buttons,
             charging, OTG power, USB speed, rotation fix, screen driver.
  Report     everything as text: "Copy" or "Save on the desktop" for a
             bug report.

"Test the GPU" (Settings > Help) switches the graphics chip on for a moment,
loads its microcode (folder "gpu", by Qualcomm, see LICENSE.qcom.txt there)
and lets it run a few commands. It makes nothing faster yet. The tablet may freeze: save
your work first. If it freezes, hold Power and Volume Down until it restarts and
save a report; it shows where the test stopped.

If the screen rotates the wrong way, pick another "Rotation fix" entry
(try "1: upside down" first).

The installer also adds the "T550 power mode helper" service
(t550info.exe /service, starts with Windows, no window). Windows 10 tells
only programs about the power mode slider, not drivers; the helper passes
it on to the CPU speed driver. It also keeps the clock right and runs the
button actions that need a program.


Buttons
-------
T550 Drivers > Settings > Buttons: Recent, Back, Home, Volume Up, Volume
Down and the power key (short press, hold, long hold) can each do one of
these: Start menu, open apps, back, Escape, show the desktop, close the
window, screenshot, volume, mute, music keys, screen off, lock, slide to
shut down, shut down, restart, nothing, and more. "Custom key
combination..." sends any keys you pick; "Custom program, file or web
page..." opens what you enter, without administrator rights.
  - The hold time of the power key is 1 to 4 seconds (1.5 at first), the
    long hold 5 to 7 seconds (it does nothing at first).
  - While the screen is off, Power and Home always turn it on first.
  - If Windows is frozen: hold Power and Volume Down together for about 10
    seconds. The power chip then restarts the tablet by itself; no setting
    changes that. The app shows the time that is set in your tablet.
  - "Reset buttons to defaults" puts everything back.
  - Programs, shut down, restart and "slide to shut down" need the T550
    Drivers app to be installed (its helper runs them).


GPU driver (work in progress)
-----------------------------
The first part of the graphics driver: it shows the Windows picture in
place of Microsoft's basic screen driver. The processor still copies the
picture, so do not expect more speed yet. New: tear-free pictures. The
driver prepares every new picture out of sight, and the display unit
swaps it in between two refreshes. If a check at the start finds anything
unexpected, the driver goes on without this. It is only installed when you
tick it. The GPU test in Settings > Help needs Microsoft's screen driver.
  - At the first start with it, a window asks if the picture looks right.
    Yes keeps it. No, or no answer, and the next start uses Microsoft's
    screen driver again.
  - If the screen stays black: hold Power and Volume Down together until
    the tablet restarts. That start uses Microsoft's driver.
  - If even that does not help: hold Volume Up while Windows starts (from
    the Windows logo on); then no T550 driver loads.
  - While it is switched off this way, Windows may not turn the screen
    with the tablet. Removing "GPU driver" with the uninstaller
    brings Microsoft's driver back completely.
  - T550 Drivers > Settings > Graphics shows which driver is in use and
    switches between them (from the next start on).

GPU mode (experimental, off at first; needs firmware v0.61)
  In the normal mode of the GPU driver the processor copies the picture.
  In the GPU mode the graphics chip (Adreno 306) does it, and Windows sees
  a full graphics driver with Direct3D (level 9.1, no depth test yet; the
  OpenGL part comes later). At every start the driver first tries seven
  small drawings; if one is wrong, the GPU mode stays off by itself.
  - Switch it on with T550 Drivers > Settings > Graphics > "Try the GPU
    mode at the next start", then restart.
  - After the start a window asks if the picture looks right. Yes keeps
    the mode, No switches it off.
  - Black screen? Just wait. Without your answer the tablet restarts by
    itself after about 5 minutes and uses the normal mode again. Holding
    Power and Volume Down until it restarts does the same.
  - Way out at any time, without Windows' question for administrator
    rights: the shortcut "Switch GPU mode off" on the desktop.
  - Then please save a report: it also contains the numbers of the last
    start with the GPU mode.


Date and time
-------------
The clock in the tablet's power chip keeps counting while the tablet is
off, but the date cannot be stored in it. The drivers' helper keeps the
difference and sets Windows' time at every start.
New, for other systems too: it also saves the difference in the small file
EFI\T550\clock.bin on the boot partition. Firmware v0.61 or newer reads it
and gives every system started from it the right time.
  - Set the time in Windows once. After changing it, wait half a minute
    or shut down normally.
  - The clock holds local time, as on most PCs. Linux expects UTC unless
    it is told otherwise.
  - If the battery runs completely empty, set the time in Windows again.


USB speed
---------
The driver first connects a USB stick at high speed (480 Mbit/s). If that
link does not hold, the stick is connected at 12 Mbit/s (about 1 MB/s)
about 2 seconds later, without unplugging it. There are four settings of
the USB chip to try, one per plug-in; the first one that works is kept.
So on the first use: plug the stick in, wait 10 seconds, unplug it, wait
10 seconds, and repeat this up to four times. Do not copy files during
this test. The USB card in the app shows the result.
When none of them works, USB stays at 12 Mbit/s. To repeat the test,
switch "USB at 12 Mbit/s only" in the app's settings on and off again.
Switched on, high speed is never tried.


Windows power modes
-------------------
In the automatic speed mode the CPU follows the power mode slider (click
the battery icon in the taskbar):
  Battery saver        at most 800 MHz, slow to speed up
  Better battery       at most 1094 MHz
  Better performance   up to the top speed, 998 MHz at once under load
    (the default)
  Best performance     never below 800 MHz, top speed at once under load
  Game mode            never below 400 MHz, 1190 MHz at once under load
The top speed is 1190 MHz, or the overclock speed when overclock is on.
Battery saver also counts when it switches on by itself. The power plans
"Power saver" and "High performance" count like Better battery and Best
performance.


Overclock (at your own risk)
----------------------------
T550 Drivers > Settings > Processor > "Overclock" allows 1248, 1305.6,
1363.2 or 1401.6 MHz, with a CPU voltage (VDD_APC) of 1.25 V to 1.40 V
in 12.5 mV steps. It stays off until you switch it on. Above 1190 MHz
the chip runs outside Samsung's limits: Windows can freeze or crash, and
more voltage means more heat and more wear.
  - Overclock speeds start 30 s after the driver starts, and pause while
    the CPU is 70 C or warmer (until it is below 62 C again).
  - If Windows does not shut down properly while overclocked (a crash,
    a freeze, holding the power key), the next start runs without
    overclock, and the app says so.
  - Overclock speeds never get less voltage than the stock top speed,
    and never more than 1.40 V.
  - All four cores share one clock and one voltage, so there is no
    speed per core; the app shows the load of every core.


If something goes wrong
-----------------------
Hold Volume Up while Windows starts - from the moment the Windows logo
appears until the desktop. Then none of the T550 drivers loads for that
start. (Volume Up held earlier, before the Windows logo, opens the
firmware's boot menu instead.) Without the drivers, "Shut down" restarts
the tablet, as before.

Every driver can also be switched off permanently with the registry value
HKLM\SYSTEM\CurrentControlSet\Services\<driver>\Parameters\Disable = 1.

Remove: Settings > Apps > "SM-T550 Drivers" > Uninstall, or Control
Panel > Programs and Features. Tick what to remove (Select all /
Deselect all). The other parts keep working; removing everything also
removes the certificate, the files and the T550 power mode helper
service. To add a part again, run the installer: it lists every part
with a check box.


Test mode
---------
The drivers are signed with a self-made test certificate, so Windows has
to run in test signing mode ("Test Mode" in the corner of the desktop).
The installer turns it on; it works after a restart. The tablet's date
must be right (the installer checks it): Windows does not install drivers
whose certificate is not valid on the current date.


Not included yet
----------------
Wi-Fi, Bluetooth, sound, real display driver (smooth brightness, auto
brightness), faster SD card, GPU. Cameras and hardware video decoding are
not possible.
