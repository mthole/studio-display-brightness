# Troubleshooting

For relay commands, use the installed `sdb-relay.exe` in
`%LOCALAPPDATA%\Programs\StudioDisplayBrightness`. Right-click the sun for
**Copy diagnostics** or **Open log**. The log is
`%LOCALAPPDATA%\StudioDisplayBrightness\relay.log`.

From PowerShell, pipe every relay command to `Out-String`, e.g.
`& "$env:LOCALAPPDATA\Programs\StudioDisplayBrightness\sdb-relay.exe" status --json | Out-String`.
The relay is a windowless program: without the pipe PowerShell neither waits for it
nor sets `$LASTEXITCODE`, and a `stop --wait` returns before the relay has exited.
See [Relay commands](README.md#relay-commands).

## "File in use" when replacing sdb-relay.exe

The relay was still running. `stop --wait` without `| Out-String` returns at once in
PowerShell, so the next command runs while the relay is still shutting down. Run
`... stop --wait | Out-String` first, check `$LASTEXITCODE` is 0 or 3 (not running),
then replace the file and start it with `Start-Process`. `scripts\install-relay.ps1
-Upgrade` does all of this for you.

## No brightness slider

Run `.\driver\driver-status.ps1` from the checkout or extracted package.
Look for `DISPLAY\APPAE3A`, `BrightnessControl` set to 3, and `SbppMonFilter`
below `monitor.sys` in the active stack. Check the three setup results and
the WMI brightness instance. If the monitor is absent, check the connection.
A staged driver needs the matching 2022 display attached. If Windows reports a
driver problem, check the [installation requirements](README.md#requirements).

## Grayed-out slider

If WMI brightness exists, the Display Enhancement Service may have started
before the driver was ready. Restart it once from elevated PowerShell with
`Restart-Service DisplayEnhancementService`. The installer normally does this.
The tray slider waits for a connected driver and recent panel I/O.

## Slider moves but the panel doesn't

Check `sdb-relay status --json` and the [exit codes](README.md#relay-commands).
Windows can show a request before the panel confirms it. For code 3, start
the installed relay on the desktop. For 4, check USB. For 5, check driver
setup and whether another client holds the bridge. For 7, check the log for
timeouts and try **Restart relay**. Avoid competing brightness apps and
check whether a calibrated reference mode locks brightness.

## Missing tray icon

Check the notification-area overflow, then the session and tray fields in
`status --json`. `--no-tray` deliberately hides the icon. Explorer may take
a few seconds to accept it after restart. With `-NoStart` or an SSH install,
use the printed start command on the desktop or sign in again with login
startup enabled. Use an unpackaged shell for setup.

## Automatic brightness disappeared

Check `.\scripts\light-sensor.ps1 -Action Status`. Apple's
`AppleDisplayNull64.inf` gives apps raw access and hides the sensor from
Windows. See [Automatic brightness](README.md#automatic-brightness) for
switching to the Windows sensor driver and restoring the previous binding.

## Works on the desktop but status fails over SSH

Use the same Windows account and 0.5.0 binary in both sessions. Check
`sdb-relay version` and look for `falling back to Local` in the log. Local
objects are session-specific, including those used by 0.4.0. Check status
on the desktop in that case. See [Upgrading from 0.4.0](CHANGELOG.md#upgrading-from-040).

## Video works but Apple USB devices are absent

Video can work without USB data. Check Device Manager for the display's USB
devices (`VID_05AC&PID_1114`). Verify that the cable and Thunderbolt path
carry USB, reconnect and allow time for enumeration. The relay retries
automatically once the devices appear.
