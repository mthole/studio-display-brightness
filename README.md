# Studio Display brightness for Windows

Makes Windows treat an Apple Studio Display like a laptop's own screen, so Windows'
built-in brightness controls work on it:

- the brightness slider in **Settings > System > Display**, and the one in **Quick Settings**
- anything that asks Windows to change the brightness, such as **Logi Options+**'s
  brightness keys on an MX Keys keyboard
- Windows' **automatic brightness**, using the light sensor built into the display

**Status: an experiment that has run on one PC.** It needs Windows' test-signing mode,
which has real costs ([What it costs](#what-it-costs)). If all you want is to change the
brightness, [easier options exist](#other-ways-to-do-this). Read both sections before
installing anything.

## How it works

Apple's displays don't answer DDC/CI, the channel most monitors take brightness commands
over. A Studio Display takes its brightness over USB instead, which Windows knows nothing
about, so Windows reports the display as having no brightness control.

Windows can already run a brightness slider for a laptop panel by asking the laptop's
firmware three questions: which levels exist, what the level is now, and "set this
level". This project answers those questions for the Studio Display.

```
Settings / Quick Settings sliders    automatic brightness    Logi Options+, scripts
              |                              |                          |
              +------------ Windows' brightness service ----------------+
                                    |
                              monitor.sys
                                    |
                 driver/   SbppMonFilter.sys   kernel filter, answers as the firmware would
                                    |
                 relay/    sdb-relay.exe       ordinary program, writes the level to the panel
                                    |   USB
                             the Studio Display
```

- **The driver** (`driver/`) is a small kernel filter under Windows' monitor driver. It has
  no USB code. It hands each "set this level" to the relay and remembers the level for when
  Windows asks. Design notes: [driver/README.md](driver/README.md).
- **The relay** (`relay/`) is a background program whose only window is a notification-area
  icon: an amber sun while it is connected to the driver, grey and hollow while it waits for
  the display or the driver, and no icon when it isn't running. Left-click opens a
  brightness slider (it sets the level through Windows' power plan, so Windows stays the
  owner); right-click has the current level, Display settings, Open log, Restart relay and
  Quit relay. `sdb-relay run --no-tray` runs without it. It writes each level to
  the panel, reports back what it applied, and never decides a level itself. It also
  applies the key presses that Windows drops (see below).

### The key presses Windows drops

When a program sets the brightness through Windows' WMI call, as Logi Options+ does for
its brightness keys, Windows' brightness service ignores any request that matches a level
it applied in the last one to three seconds. Sweep up with the keys and straight back
down, and the first few presses down are thrown away. In one test without the fix, 46 of
136 key presses never reached the panel.

The dropped request never reaches the driver, but the power plan's brightness setting
changes every time. The relay watches that setting and applies what the service skipped.
`sdb-relay run --raw` turns this off and only logs what was dropped, for comparison.

## Requirements

- An Apple **Studio Display (2022)**, connected with a cable that carries its USB.
  No other model is matched.
- A **desktop PC**. On a laptop this would compete with the built-in screen.
- **Windows 11, x64**, with **Secure Boot off** and test-signing mode on.
- To build from source: Visual Studio 2022 with the C++ tools (relay), and the
  [Enterprise WDK](https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk)
  ISO (driver). The release package needs neither.

## Install

Read [What it costs](#what-it-costs) first.

Use a normal, unpackaged shell. MSIX apps can redirect the login entry and
AppData. Over SSH or with `-NoStart`, start the relay from the desktop using
the command printed by the installer, or sign in again. With the display
disconnected, the driver is staged and the relay waits for it.

### From a release

The [release package](https://github.com/mthole/studio-display-brightness/releases) has the
relay and the driver already built, so there is nothing to compile.

1. Turn Secure Boot off in your PC's firmware settings. If the drive uses BitLocker, have
   your recovery key handy first.
2. In an elevated prompt, run `bcdedit /set testsigning on`, then reboot.
3. Extract the whole zip to a folder you will keep, and double-click `install.cmd`.
   It asks for administrator rights once.

The driver in the package is not signed. The installer makes a certificate on your own PC
and signs the driver with it there, so no certificate from this project is ever added to
your machine. `install.ps1` is short and says what each step does; read it first if you
like. To remove everything, double-click `uninstall.cmd`.

### From source

The steps below build the driver with the Enterprise WDK ISO, sign it and install it on
this PC. Without the ISO, `driver/build-driver-nuget.ps1` builds the same driver with the
kit from NuGet packages, unsigned, and `tools/make-release.ps1 -SkipBuild` turns that into
the release package. GitHub Actions builds every push that way; the package is attached to
each run.

```powershell
# 1. Build and test-sign the driver (not elevated). Looks for Downloads\EWDK*.iso.
#    Creates a test certificate in your user store; its private key cannot be exported.
pwsh -File driver\build-driver.ps1

# 2. Once, elevated, then reboot. Secure Boot must be off.
bcdedit /set testsigning on

# 3. Elevated: makes a restore point, trusts the test certificate, installs the driver
#    and restarts Windows' brightness service.
pwsh -File driver\install-dev.ps1

# 4. Build the relay, then install and start it (not elevated).
pwsh -File build.ps1
pwsh -File scripts\install-relay.ps1

# 5. Check.
pwsh -File driver\driver-status.ps1
```

The slider should now be in Settings and Quick Settings, and move the panel.

For a relay-only upgrade, build the relay or extract a new package and run
`.\scripts\install-relay.ps1 -Upgrade` from its root. It keeps the previous
binary as `sdb-relay.prev.exe` and preserves the login policy.

### Automatic brightness

With the driver installed, Settings > System > Display > Brightness gains
"Change brightness automatically when lighting changes", provided Windows can see the
display's light sensor. On a PC that has never had Apple's Boot Camp display drivers,
it can.

If you have installed Apple's `AppleDisplayNull64.inf` (Boot Camp, or for
Studio Brightness++), that file claims the sensor and hands it to apps as raw data, which
hides it from Windows. To give it back to Windows, in an elevated PowerShell, from the
repo or the extracted package:

```powershell
.\scripts\light-sensor.ps1 -Action Switch    # -Action Revert restores the previous INF
```

If PowerShell refuses to run the script, start it as
`powershell -ExecutionPolicy Bypass -File scripts\light-sensor.ps1 -Action Switch`.

The sensor can go to Windows or to apps, not both.

## Uninstall

If you installed from a release, double-click `uninstall.cmd` in the folder you extracted.
It verifies driver removal before removing trust and the relay. If it asks
for a reboot, keep test signing on, reboot and run uninstall again. Only after
success, run `bcdedit /set testsigning off` elevated, reboot and turn Secure Boot
back on. See [standalone recovery](driver/README.md#standalone-recovery-over-ssh).

Uninstall first, then turn test signing off. In the other order Windows won't load the
driver, and the display's entry in Device Manager shows an error until you uninstall or
turn test signing back on. The picture itself should be unaffected.

If you installed from source:

```powershell
pwsh -File driver\uninstall-dev.ps1 -RemoveCertificate   # elevated
# Only after verified success (exit 0), in an ordinary shell
pwsh -File scripts\uninstall-relay.ps1
```

## What it costs

- **Test-signing mode.** Windows 11 only loads kernel drivers Microsoft has signed. This
  one is signed with a certificate you make yourself, so Windows must be in
  [test-signing mode](https://learn.microsoft.com/windows-hardware/drivers/install/the-testsigning-boot-configuration-option):
  Secure Boot off, and a "Test Mode" watermark on the desktop.
- **Anti-cheat.** Some kernel anti-cheat refuses to run in test mode, so some games won't
  start while it is on.
- **A certificate you have to trust.** The installer adds the test certificate to the
  machine's trusted root and trusted publisher stores. `-RemoveCertificate` takes it out.
- **Kernel code.** A bug in a kernel driver crashes the PC. The driver is about 950 lines
  and is written to fall back to doing nothing if any part of its setup fails.
- **The relay must be running.** Without it the slider moves and the panel doesn't.
- **Windows now manages the display.** It dims it after the power plan's idle timeout and
  sets the brightness again on wake, as it would for a laptop screen.

A driver signed by Microsoft would remove the first three. That needs an
extended-validation code-signing certificate and a company account in Microsoft's
hardware developer program, and has not been done.

## Tested on

One PC: a Studio Display (2022), Windows 11 preview build 26300, an NVIDIA RTX 3080 and
an ASUS ThunderboltEX 3-TR add-in card, with a Logitech MX Keys on a Bolt receiver through
Logi Options+.

- Both sliders, fast drags included.
- MX Keys brightness keys through Logi Options+, including holds and quick reversals.
- Windows' automatic brightness, following the room's light.
- Uninstalling and installing with the 0.4.0 release package, built by GitHub Actions.
- An earlier build of the driver has been through reboots, with Studio Brightness++ as its
  client.

Not tested: any other display model, more than one Studio Display, a laptop, the 0.4.0
build or the relay across sleep or a reboot, a PC with no signing certificate from an
earlier install, keyboards that send standard brightness keys, and
`light-sensor.ps1 -Action Revert`.

## Limits

- **One display.** A second Studio Display gets no slider of its own.
- **The relay runs per user,** from login. Nothing writes the panel at the sign-in screen
  before the first login.
- **Reference modes.** The display's calibrated presets lock its brightness. The relay
  does not check for them.
- **Names.** The driver's internal names (`SbppMonFilter`, `\\.\SbppBridge`, the INF's
  provider string) date from its start inside Studio Brightness++. They will change, with
  a rebuild and a re-test.

## Other ways to do this

- **[Studio Brightness++](https://github.com/LitteRabbit-37/Studio-Brightness-PlusPlus)**:
  a tray app that talks to Apple displays directly, with a slider, shortcuts and its own
  automatic brightness. No driver, no test mode. Start here unless you specifically want
  Windows' own controls. Don't run its automatic brightness alongside this project: both
  would be setting the same panel.
- **[Apple and LG display sensor drivers](https://github.com/FluorescentHallucinogen/apple-studio-display-xdr-sensors-fix-windows-driver)**:
  gets the light and orientation sensors working for apps, including on newer models.
- **[Twinkle Tray](https://twinkletray.com/)** and
  **[Monitorian](https://github.com/emoacht/Monitorian)**: for monitors that support
  DDC/CI. Apple's displays don't.

## Where it came from

The driver began as a [pull request to Studio Brightness++](https://github.com/LitteRabbit-37/Studio-Brightness-PlusPlus/pull/33),
with that app as the driver's client. It moved here because, once Windows can dim the
display, Windows wants to own brightness completely, and an app that also sets it gets in
the way. Thanks to LitteRabbit-37 for Studio Brightness++, whose notes on the display's
USB protocol made this possible, and to FluorescentHallucinogen for suggesting the split.

Built with [Claude](https://claude.com/claude-code), working together on the PC. I set the
direction, made the design calls and did the testing; Claude wrote the code and did the
reverse engineering.

## License

[MIT](LICENSE).
