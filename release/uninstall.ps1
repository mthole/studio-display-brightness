<#
.SYNOPSIS
  Removes Studio Display brightness: the relay, the driver and the certificate's trust.

.DESCRIPTION
  Run it from an ordinary (not elevated) PowerShell window, or double-click uninstall.cmd.
  It asks for administrator rights once, for the driver step.

  RUN THIS BEFORE TURNING TEST-SIGNING MODE OFF. With test signing off, Windows refuses
  to load the driver, and the monitor's device entry fails along with it.

    1. Stops the relay, removes it from login and deletes its installed copy.
    2. With administrator rights: removes the driver, its settings and the
       certificate from the machine's trusted stores, and restarts Windows'
       brightness service.

  It does not touch test-signing mode. Turn that off yourself afterwards, elevated:
      bcdedit /set testsigning off     then reboot, and turn Secure Boot back on.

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

Step 1 'Removing the relay'
& (Join-Path $root 'scripts\uninstall-relay.ps1') | ForEach-Object { "$_" -split "`r?`n" } | ForEach-Object { Write-Host ("    {0}" -f $_) }

Step 2 'Removing the driver (Windows will ask for administrator rights)'
$shell = (Get-Process -Id $PID).Path
$args2 = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f (Join-Path $root 'elevated.ps1')),
           '-Script', ('"{0}"' -f (Join-Path $root 'driver\uninstall-dev.ps1')), '-Log', ('"{0}"' -f $log), '-RemoveCertificate')
if (Test-Path $log) { Remove-Item $log -Force }
try {
  $p = Start-Process -FilePath $shell -Verb RunAs -ArgumentList $args2 -Wait -PassThru
} catch {
  throw 'The administrator prompt was declined or could not be shown. The driver is still installed. Run uninstall again to retry.'
}
if (Test-Path $log) { Get-Content $log | ForEach-Object { Write-Host ("    | {0}" -f $_) } }
if ($p.ExitCode -ne 0) { throw ("The driver step failed (exit {0}). The lines above say why." -f $p.ExitCode) }

if ($RemoveSigningKey) {
  Step 3 'Deleting this PC''s signing certificate and key'
  Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $certSubject } | ForEach-Object {
    Remove-Item $_.PSPath -DeleteKey
    Write-Host ("    deleted {0}" -f $_.Thumbprint)
  }
}

Write-Host ''
Write-Host 'Removed. Test-signing mode is still on. To turn it off, in an elevated prompt:'
Write-Host '    bcdedit /set testsigning off'
Write-Host 'then reboot, and turn Secure Boot back on in your PC''s firmware settings.'
