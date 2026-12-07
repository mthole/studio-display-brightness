# Removes sdb-relay for the current user: stops it, removes the start-at-login entry and
# deletes the installed copy. No elevation needed.
#
# The log folder (%LOCALAPPDATA%\StudioDisplayBrightness) is left alone; delete it by hand
# if you want it gone. The driver is separate: driver\uninstall-dev.ps1.
$ErrorActionPreference = 'Stop'
$install = Join-Path $env:LOCALAPPDATA 'Programs\StudioDisplayBrightness'
$exe     = Join-Path $install 'sdb-relay.exe'
$runKey  = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$runName = 'StudioDisplayBrightnessRelay'

if ((Test-Path $exe) -and (Get-Process sdb-relay -ErrorAction SilentlyContinue)) {
    & $exe stop | Out-Null
    Start-Sleep -Milliseconds 800
}
Get-Process sdb-relay -ErrorAction SilentlyContinue | Stop-Process -Force
if ((Get-ItemProperty $runKey -ErrorAction SilentlyContinue).$runName) {
    Remove-ItemProperty $runKey -Name $runName
    'removed the start-at-login entry'
}
if (Test-Path $install) {
    Remove-Item $install -Recurse -Force
    "deleted $install"
}
'The relay is gone. With the driver still installed, the Windows slider now moves without the panel following.'
