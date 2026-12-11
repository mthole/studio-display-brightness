# SbppMonFilter - the driver

**Status: experimental, test-signed.** A kernel filter that makes Windows treat the
Studio Display like a laptop panel. Install, uninstall and costs are in the
[top-level README](../README.md); this file is how it works.

With it:

- the **Settings > System > Display brightness slider** and the **Quick Settings slider**
  appear and drive the panel,
- Windows' brightness API works (`WmiSetBrightness`, legacy
  `IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS`), and so do its callers, such as Logi Options+'s
  brightness keys on MX Keys keyboards,
- Windows' automatic brightness can drive the display, given a light sensor it can read.

Each brightness Windows sets is handed to one user-mode client, the relay
(`relay/relay.cpp`), which writes it to the panel over HID. **The relay has to be
running** for Windows' controls to do anything.

## How Windows decides a monitor has brightness

`monitor.sys`, the function driver of every monitor devnode, can control brightness two
ways, chosen by the `BrightnessControl` DWORD in the monitor's software key
(`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e96e-...}\NNNN`). Value 3 means: this
external-connector display is the system's brightness target (bit 0), controlled through
ACPI (bit 1). Microsoft documents the value
[here](https://learn.microsoft.com/windows-hardware/drivers/display/supporting-brightness-controls-for-external-display-connectors).
In ACPI mode monitor.sys sends `IOCTL_ACPI_ASYNC_EVAL_METHOD` **down its own device
stack** for the standard ACPI brightness methods, and asks the stack for
`GUID_ACPI_INTERFACE_STANDARD2` to register for notifications.

On a laptop ACPI.sys answers from the firmware. On a desktop monitor nothing does, so this
filter sits **below** monitor.sys and answers them:

| Method | Answer |
|---|---|
| `_BCL` | 103 integers: AC default 100, DC default 100, then 0..100 |
| `_BQC` | cached Windows level, updated on request and by matching relay reports |
| `_BCM(n)` | handed to the relay; succeeds once queued |
| anything else | passed down untouched |

plus an `ACPI_INTERFACE_STANDARD2` that accepts the notification registration
(general-purpose-event calls are declined). monitor.sys then publishes
`WmiMonitorBrightness` and serves the requests of the **Display Enhancement Service**
(DES), which is what the Settings and Quick Settings sliders talk to.

**DES only looks once.** It decides which displays have a brightness when it starts.
After a first install the slider shows grayed out until DES restarts; `install-dev.ps1`
restarts it for you. From then on DES picks the display up again across monitor
reconnects on its own.

With the driver in place, DES also applies the power plan's **dim display after** setting
to the display, and re-applies its brightness on resume and display-on.

## Design

```
Settings / Quick Settings          Logi Options+, scripts      legacy \\.\LCD
            |                               |                        |
  Display Enhancement Service        root\wmi WmiSetBrightness       |
            |                               |                        |
            +---------------------> monitor.sys <--------------------+
                                        |  IOCTL_ACPI_ASYNC_EVAL_METHOD: _BCL / _BQC / _BCM
                    SbppMonFilter.sys  (KMDF lower filter on DISPLAY\APPAE3A)
                                        |
            \\.\SbppBridge  control device: the relay pends IOCTL_SBPP_WAIT_REQUEST,
                            sends IOCTL_SBPP_REPORT_LEVEL (include/sbpp_bridge.h)
                                        |
            sdb-relay.exe   relay/relay.cpp: writes each request to the panel and
                            reports every level back
```

- **Sequencing.** Requests carry a sequence number; the relay echoes the one it has
  applied, and the driver takes a reported level only once the relay has caught up, so a
  late report never rewinds a newer request (Options+ sends a new level every 140-200 ms
  while a key is held).
- **Requests the service drops.** `WmiSetBrightness` (and a power-plan write) changes the
  plan's *Display brightness* setting, and the Display Enhancement Service applies the
  change - unless the value equals one it applied itself in the last 1-3 s, which it
  takes for the echo of its own write and drops (`des.dll`, the power-setting callback in
  the manual brightness manager). Reversing direction with brightness keys hits exactly
  that: 42 -> 32 -> 42 loses the second 42, and Windows then reports a level the panel is
  not at. Laptop Fn keys and the Settings slider reach the service by other routes, so it
  is not seen there. The dropped request never reaches this driver. The plan setting
  itself always changes, so the relay watches it (`PowerSettingRegisterNotification`) and
  applies what the service dropped; when the service does apply a request, the driver's
  `_BCM` and the plan change carry the same level and the second is a no-op.
- **Monitor reconnects.** The filter cancels the relay's wait when its monitor goes
  away. If the old handle still holds the name, the new filter retries creating
  `\\.\SbppBridge` after 500 ms, doubling the delay up to 30 seconds and continuing
  while attached. Each attachment has its own generation, so an old handle cannot
  report a level to the new one.
- **One client.** Only the file object that opened the exclusive control device can
  wait or report. It can have one wait outstanding. A second gets `STATUS_DEVICE_BUSY`.
  Protocol v1 reports accept 0..100 percent and only the `SBPP_REPORT_ADJUSTABLE` flag
  bit. The driver sets the request's reserved field to zero.
- **Partial setup.** The I/O queue, ACPI interface and bridge device can succeed or
  fail independently. The filter tries to leave the monitor usable. Check all three
  setup results in `driver-status.ps1` even when the monitor starts.
- **One display.** The first matching monitor is bridged; a second Studio Display stays
  pass-through.

The kernel side has no HID code at all. The relay owns the HID device, and does the
matching the driver cannot: the monitor devnode and the display's USB interfaces sit in
different PnP containers.

### Reading status

`.\driver\driver-status.ps1` shows the active device stack, setup results and
Windows' `CurrentBrightness`. The driver caches a requested level immediately,
so this value can move before any USB write, even with no relay. A matching
relay report can update the cache once the request has been handled.

`sdb-relay status --json` shows `panel.brightness` from the relay's last successful
write or read. A successful write can precede physical confirmation. Check
`lastSuccessfulReadSecondsAgo` for read freshness and `lastSuccessfulIoSecondsAgo`
for either kind of I/O. The snapshot has no separate last-read percentage.
Look for `panel reads` in the relay log for changed levels confirmed by readback.

### Who can use the bridge

The device grants SYSTEM and Administrators full access and interactive users read
and write access (`D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)`). The relay needs both
rights to use the IOCTLs from an ordinary, unelevated desktop session.

This assumes you trust the interactive users and their applications. Any of them
can open the bridge first, keep the relay out, receive brightness requests and
report a false level to Windows. The driver does not authenticate the executable
or select a particular session. Duplicated handles share the same file object.

## Files

| File | |
|---|---|
| `SbppMonFilter/SbppMonFilter.c` | The filter. |
| `SbppMonFilter/SbppMonFilter.inf` | Extension INF: adds the lower filter via `[DDInstall.Filters]` and sets `BrightnessControl`; `monitor.inf` stays the function driver. |
| `SbppMonFilter/SbppMonFilter.vcxproj` | KMDF 1.15, x64. |
| `build-driver.ps1` | EWDK build, test-signs the `.sys` and `.cat`. Not elevated. `-Unsigned` also writes the unsigned package that releases ship. |
| `build-driver-nuget.ps1` | The same driver built with the kit from NuGet (`packages.config`, `Directory.Build.props`), unsigned. What CI runs. It stamps the INF itself and skips ApiValidator, because the NuGet kit has neither tool; the EWDK build runs both. |
| `install-dev.ps1` | Elevated install. |
| `uninstall-dev.ps1` | Elevated removal: packages, filter, service, `BrightnessControl`; `-RemoveCertificate`. |
| `driver-status.ps1` | Stack position, setup results, relay connection, Windows' level; `-SetTo`. |
| `capture-trace.ps1` | Elevated. Records an ETW trace of the driver (TraceLogging provider `StudioBrightnessPlusPlus.SbppMonFilter`, `{c43e7bfe-0d43-589f-3d47-c8b80e7a7919}`) together with monitor.sys and the power and display providers. |

The names (`SbppMonFilter`, `SbppBridge`, the trace provider, the INF's provider string)
date from the driver's start inside Studio Brightness++, whose app was its first client.

## Tested

Studio Display (2022), Windows 11 26300, NVIDIA RTX 3080 over a Thunderbolt add-in card.

With the relay as the client:

- The Settings slider drives the panel, fast drags included.
- `WmiSetBrightness` produced one `_BCM` per call, written by the relay; Windows' level
  matched the panel afterwards.
- Logi Options+ MX Keys brightness keys: +-10 per press, holds and fast direction
  reversals included. Every press reached the panel (23 of 23 in one run, 9 of them
  dropped by the service and applied by the relay).
- Windows' automatic brightness ramped the panel in 1% steps as the room's light changed.

Earlier, with Studio Brightness++ as the client:

- The legacy `\\.\LCD` set produced one `_BCM`.
- Monitor devnode restarts with the client connected: it reconnected in about 2 s each
  time.
- Two reboots with the driver installed: it loaded both times, and after the second the
  slider worked without a manual restart of DES.

Not yet tested: other Apple displays, PCs with a built-in display, and the relay across
a monitor reconnect or sleep on 0.5.0.

## Standalone recovery over SSH

From an elevated 64-bit shell, run this in a fresh checkout or extracted
package. Only `driver\uninstall-dev.ps1` and the adjacent `driver\common.ps1`
are needed. The original release directory, build tools and relay are unnecessary.

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\driver\uninstall-dev.ps1 -RemoveCertificate
$LASTEXITCODE
```

- **0** means driver removal was verified. Only then follow the instructions
  for turning off test signing.
- **3010** means keep test signing on, reboot and repeat the command.
- **Any other result** means removal failed. Keep test signing on, correct the
  reported error and retry.

The driver installer saves the monitor settings and certificate ownership in
`HKLM\SOFTWARE\StudioDisplayBrightness\DriverState`. Without a record,
`-RemoveCertificate` warns and matches the old test subject. Omit that switch
to leave machine trust alone. The recovery command leaves the personal signing
key and the per-user login entry alone.

## Risks

- **Uninstall before turning test-signing off.** With test-signing off Windows refuses
  the test-signed filter, and a filter that fails to load takes the monitor devnode down
  with it - which is where color profiles, HDR capabilities and EDID hang. Order:
  verify removal with `uninstall-dev.ps1`, then `bcdedit /set testsigning off`, then reboot.
- **Studio Display (2022) only** (`MONITOR\APPAE3A`). Other Apple displays need their
  monitor hardware ID added to the INF, and testing.
- **Desktops only.** `BrightnessControl` makes this display the system's one brightness
  target; on a PC with a built-in display it would compete with it.
- **Kernel code.** The filter sits on the monitor devnode, which carries EDID, brightness
  and WMI - the GPU drives the picture - so a filter that fails to start should leave the
  screen working. A bug in it is still a bugcheck. If the local display is unusable,
  `uninstall-dev.ps1` can be run from an elevated remote shell.
