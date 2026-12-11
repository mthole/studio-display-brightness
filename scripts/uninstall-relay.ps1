# Removes sdb-relay for the current user: stops it, removes the start-at-login entry and
# deletes the installed copy. No elevation needed.
#
# The log folder (%LOCALAPPDATA%\StudioDisplayBrightness) is left alone; delete it by hand
# if you want it gone. The driver is separate: driver\uninstall-dev.ps1.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
Assert-Unpackaged
Stop-InstalledRelay
if ((Test-Path $runKey) -and $runName -in (Get-Item $runKey).GetValueNames()) {
    Remove-ItemProperty $runKey -Name $runName
    Write-Host 'Removed the start-at-login entry.'
}
foreach ($file in $exe, (Join-Path $install 'sdb-relay.prev.exe')) {
    if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file -Force }
}
Write-Host 'Removed the relay.'
