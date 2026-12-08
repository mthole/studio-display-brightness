Studio Display brightness for Windows
=====================================

Makes Windows' own brightness slider, brightness keys (through software such as
Logi Options+) and automatic brightness work with an Apple Studio Display (2022).

EXPERIMENTAL. It has run on one PC. Read "What it costs" in the full README
before installing:  https://github.com/mthole/studio-display-brightness

You need
--------
- An Apple Studio Display (2022), connected with a cable that carries its USB.
- A desktop PC running 64-bit Windows 11. Not a laptop.
- Windows in test-signing mode, which needs Secure Boot turned off. Windows shows
  a "Test Mode" watermark while it is on, and some games' anti-cheat won't run.

Install
-------
1. Turn Secure Boot off in your PC's firmware settings. If the drive uses
   BitLocker, have your recovery key to hand first.
2. In an elevated prompt:   bcdedit /set testsigning on      then reboot.
3. Extract this whole zip to a folder you will keep, then double-click
   install.cmd. It asks for administrator rights once.

The installer makes a signing certificate on your own PC and signs the driver
with it there. Nothing in this package is signed by anyone else, and no
certificate from anyone else is added to your PC.

Uninstall
---------
Double-click uninstall.cmd BEFORE turning test-signing mode off. With test
signing off, Windows refuses to load the driver and the monitor's device entry
fails along with it. Afterwards:   bcdedit /set testsigning off   then reboot,
and turn Secure Boot back on.

Automatic brightness
--------------------
Settings > System > Display > Brightness gains "Change brightness automatically
when lighting changes" if Windows can see the display's light sensor. If you
have installed Apple's Boot Camp display drivers or a sensor driver package for
apps, they hide the sensor from Windows. To give it back, in an elevated
PowerShell:   .\scripts\light-sensor.ps1 -Action Switch

What is in here
---------------
install.cmd, uninstall.cmd     start here
install.ps1, uninstall.ps1     what they run; read them first if you like
bin\sdb-relay.exe              the relay: writes each brightness level to the display
driver\package\                the driver, unsigned, as built from the source
driver\, scripts\              the same scripts as in the repository

Source, licence (MIT) and details:  https://github.com/mthole/studio-display-brightness
