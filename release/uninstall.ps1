<#
.SYNOPSIS
  Removes Studio Display brightness: the relay, the driver and the certificate's trust.

.DESCRIPTION
  Run it from an ordinary (not elevated) PowerShell window, or double-click uninstall.cmd.
  It asks for administrator rights once, for the driver step.

  If a reboot is requested, reboot and run this again. The relay and trust
  are left in place until driver removal is verified.

.PARAMETER RemoveSigningKey
  Also delete this PC's signing certificate and its private key from your own
  certificate store. Leave it if you may install again.
#>
param([switch]$RemoveSigningKey)
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$log  = Join-Path $root 'driver\out\uninstall-driver.log'
$certSubject = 'CN=SbppMonFilter Test Signing'

function Step([int]$n, [string]$text) {
  Write-Host ''
  Write-Host ("[{0}] {1}" -f $n, $text) -ForegroundColor Cyan
}

. "$root\scripts\common.ps1"
Assert-Unpackaged
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell for driver removal.' }
if (-not (Test-Path "$root\scripts\uninstall-relay.ps1")) { throw 'Missing relay uninstaller.' }
Step 1 'Removing the driver (Windows will ask for administrator rights)'
$shell = (Get-Process -Id $PID).Path
$args2 = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f (Join-Path $root 'elevated.ps1')),
           '-Script', ('"{0}"' -f (Join-Path $root 'driver\uninstall-dev.ps1')), '-Log', ('"{0}"' -f $log), '-RemoveCertificate')
if (Test-Path $log) { Remove-Item $log -Force }
try {
  $p = Start-Process -FilePath $shell -Verb RunAs -ArgumentList $args2 -Wait -PassThru
} catch {
  throw 'The administrator prompt was declined or could not be shown. Relay unchanged. Run uninstall again to retry.'
}
$rc = $p.ExitCode
if (Test-Path $log) { Get-Content $log | Out-Host }
if ($rc -eq 3010) {
  Write-Warning 'Keep test signing on. Reboot and run uninstall again to verify removal.'
  exit 3010
}
if ($rc -ne 0) { throw "Driver removal failed (exit $rc). Keep test signing on. See $log" }

Step 2 'Removing the relay'
& (Join-Path $root 'scripts\uninstall-relay.ps1')

if ($RemoveSigningKey) {
  # UAC may have used another account. Only touch this user's personal store.
  $stateKey = 'HKLM:\SOFTWARE\StudioDisplayBrightness'
  $legacy = -not (Test-Path $stateKey)
  if ($legacy) { Write-Warning "No install record. Falling back to subject '$certSubject' for private keys." }
  else { $state = Get-ItemPropertyValue $stateKey DriverState | ConvertFrom-Json }
  foreach ($c in (Get-ChildItem Cert:\CurrentUser\My | Where-Object Subject -eq $certSubject)) {
    if ($legacy -or $c.Thumbprint -in $state.Certs.Thumbprint) {
      Remove-Item -LiteralPath $c.PSPath -DeleteKey
    }
  }
}
Write-Host 'Removed. Test-signing mode is still on. To turn it off, in an elevated prompt:'
Write-Host '    bcdedit /set testsigning off'
Write-Host 'then reboot, and turn Secure Boot back on in your PC''s firmware settings.'
exit 0
