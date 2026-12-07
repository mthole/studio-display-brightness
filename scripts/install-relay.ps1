# Installs sdb-relay for the current user and starts it. No elevation needed.
#
#   - copies bin\sdb-relay.exe to %LOCALAPPDATA%\Programs\StudioDisplayBrightness
#   - adds a start-at-login entry (HKCU ...\Run), unless -NoAutostart
#   - starts it now
#
# Run build.ps1 first. Running this again replaces the installed copy with the new build.
# Undo with uninstall-relay.ps1.
param(
    [switch]$NoAutostart,
    [switch]$Raw   # run with --raw: log the key presses Windows drops instead of applying them
)

$ErrorActionPreference = 'Stop'
$root    = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$built   = Join-Path $root 'bin\sdb-relay.exe'
$install = Join-Path $env:LOCALAPPDATA 'Programs\StudioDisplayBrightness'
$exe     = Join-Path $install 'sdb-relay.exe'
$runKey  = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$runName = 'StudioDisplayBrightnessRelay'

if (-not (Test-Path $built)) { throw "Build first (build.ps1): $built is missing." }
New-Item -ItemType Directory -Force -Path $install | Out-Null

# Stop a running relay so its file can be replaced: ask first, then insist.
if (Get-Process sdb-relay -ErrorAction SilentlyContinue) {
    if (Test-Path $exe) { & $exe stop | Out-Null; Start-Sleep -Milliseconds 800 }
    Get-Process sdb-relay -ErrorAction SilentlyContinue | Stop-Process -Force
}
Copy-Item $built $exe -Force

if ($NoAutostart) {
    Remove-ItemProperty $runKey -Name $runName -ErrorAction SilentlyContinue
} else {
    Set-ItemProperty $runKey -Name $runName -Value $(if ($Raw) { "`"$exe`" run --raw" } else { "`"$exe`"" })
    "starts at login: $exe$(if ($Raw) { ' (raw mode)' })"
}

Start-Sleep -Milliseconds 500   # the driver frees its one client slot when the old handle closes
if ($Raw) { Start-Process $exe -ArgumentList 'run', '--raw' } else { Start-Process $exe }
Start-Sleep -Seconds 2
(& $exe status | Out-String).Trim()
"log: $(Join-Path $env:LOCALAPPDATA 'StudioDisplayBrightness\relay.log')"
