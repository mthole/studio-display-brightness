<#
.SYNOPSIS
  Installs Studio Display brightness from a release package: the driver and the relay.

.DESCRIPTION
  Run it from an ordinary (not elevated) PowerShell window, or double-click install.cmd.
  It asks for administrator rights once, for the driver step only.

  What it does, in order. Each step says what it is doing as it runs:

    1. Checks the package, the PC and Windows' test-signing mode.
       It does NOT turn test signing on - that is a boot security setting, and yours.
    2. Creates a code-signing certificate for this PC, in your own certificate store.
       Its private key cannot be exported and never leaves this account.
    3. Signs the driver and its catalog with that certificate, here on this PC.
    4. Stage and verify the relay for your account.
    5. With administrator rights, install the driver. Undo the relay change
       if this fails or the prompt is cancelled.

  Undo all of it with uninstall.ps1.

.PARAMETER PrepareOnly
  Stop after step 3: make the certificate and sign the driver, install nothing.

.PARAMETER SkipRestorePoint
  Do not create a System Restore point in step 5.

.PARAMETER NoStart
  Leave relay startup to the desktop. This is automatic over SSH.
#>
param([switch]$PrepareOnly, [switch]$SkipRestorePoint, [switch]$NoStart)
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$src  = Join-Path $root 'driver\package'
$out  = Join-Path $root 'driver\out'
$stageName = 'stage-' + [guid]::NewGuid()
$out = Join-Path $out $stageName
$pkg  = Join-Path $out 'SbppMonFilter'
$cer  = Join-Path $out 'SbppMonFilter-test.cer'
$log  = Join-Path $out 'install-driver.log'
. "$root\scripts\common.ps1"
Assert-Unpackaged
$certSubject = 'CN=SbppMonFilter Test Signing'

function Step([int]$n, [string]$text) {
  Write-Host ''
  Write-Host ("[{0}] {1}" -f $n, $text) -ForegroundColor Cyan
}

# --- 1. Checks ----------------------------------------------------------------
foreach ($file in 'scripts\install-relay.ps1','driver\install-dev.ps1','driver\common.ps1','elevated.ps1') {
  if (-not (Test-Path -LiteralPath (Join-Path $root $file))) { throw "Incomplete package: $file" }
}
Step 1 'Checking the package, this PC and test-signing mode'
foreach ($f in 'SbppMonFilter.sys', 'SbppMonFilter.inf', 'SbppMonFilter.cat') {
  if (-not (Test-Path (Join-Path $src $f))) { throw "The package is incomplete: driver\package\$f is missing. Extract the whole zip first." }
}
if (-not (Test-Path (Join-Path $root 'bin\sdb-relay.exe'))) { throw 'The package is incomplete: bin\sdb-relay.exe is missing. Extract the whole zip first.' }
if ((Get-RelayVersion (Join-Path $root 'bin\sdb-relay.exe')) -lt [version]'0.5') { throw 'Invalid relay version.' }
if (-not $PrepareOnly) { Get-RelayProcess | Out-Null }
if (-not [Environment]::Is64BitOperatingSystem -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') {
  throw 'This package is for 64-bit Intel/AMD Windows only.'
}
$mon = Get-PnpDevice -Class Monitor -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'DISPLAY\APPAE3A\*' }
if ($mon) {
  Write-Host '    Studio Display (2022) found'
} else {
  Write-Host '    No Studio Display (2022) is connected. The driver only attaches to that model;' -ForegroundColor Yellow
  Write-Host '    you can go on, and it will attach when one is plugged in.' -ForegroundColor Yellow
}
if (Get-PnpDevice -Class Battery -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -match 'Battery' -and $_.InstanceId -like 'ACPI*' }) {
  Write-Host '    This looks like a laptop. The driver makes the Studio Display the one screen Windows' -ForegroundColor Yellow
  Write-Host '    dims, which would compete with the built-in screen. It is meant for desktops.' -ForegroundColor Yellow
}
$opts   = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control' -Name SystemStartOptions).SystemStartOptions
$bootOn = $opts -match 'TESTSIGNING'
Write-Host ("    test-signing mode this boot: {0}" -f $(if ($bootOn) { 'on' } else { 'OFF' }))
if (-not $bootOn -and -not $PrepareOnly) {
  Write-Host ''
  Write-Host '    Windows is not in test-signing mode, so it would refuse to load the driver.' -ForegroundColor Yellow
  Write-Host '    This script does not change boot settings. To turn it on yourself:'
  Write-Host '      1. Turn Secure Boot off in your PC''s firmware settings. If the drive uses'
  Write-Host '         BitLocker, have your recovery key handy first.'
  Write-Host '      2. In an elevated prompt:   bcdedit /set testsigning on'
  Write-Host '      3. Reboot, then run this again.'
  Write-Host '    While it is on, Windows shows a "Test Mode" watermark and some games'' anti-cheat'
  Write-Host '    will not run. Nothing has been changed.'
  exit 1
}

# --- 2. Certificate -------------------------------------------------------------
Step 2 'Finding or creating this PC''s signing certificate'
$cert = Get-ChildItem Cert:\CurrentUser\My |
        Where-Object { $_.Subject -eq $certSubject -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date).AddDays(7) } |
        Sort-Object NotAfter -Descending | Select-Object -First 1
$created = -not $cert
if ($cert) {
  Write-Host ("    using the existing one, thumbprint {0}, expires {1:yyyy-MM-dd}" -f $cert.Thumbprint, $cert.NotAfter)
} else {
  $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $certSubject `
            -CertStoreLocation Cert:\CurrentUser\My -KeyAlgorithm RSA -KeyLength 3072 `
            -HashAlgorithm SHA256 -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(2)
  Write-Host ("    created '{0}' in your certificate store, thumbprint {1}" -f $certSubject, $cert.Thumbprint)
}

# --- 3. Sign ------------------------------------------------------------------
try {
  Step 3 'Signing the driver and its catalog on this PC'
  New-Item -ItemType Directory -Force -Path $pkg | Out-Null
  foreach ($f in 'SbppMonFilter.sys','SbppMonFilter.inf','SbppMonFilter.cat') {
    $original = Join-Path $src $f
    Copy-Item -LiteralPath $original -Destination $pkg
    if ((Get-FileHash -LiteralPath $original).Hash -ne (Get-FileHash -LiteralPath (Join-Path $pkg $f)).Hash) {
      throw "Copy failed: $f"
    }
  }
  foreach ($f in 'SbppMonFilter.sys', 'SbppMonFilter.cat') {
    $path = Join-Path $pkg $f
    $sig  = Set-AuthenticodeSignature -FilePath $path -Certificate $cert -HashAlgorithm SHA256
    # 'UnknownError' is what Windows reports while the certificate is not yet trusted (step 5).
    if (-not $sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ne $cert.Thumbprint -or
        $sig.Status -notin 'Valid', 'UnknownError', 'NotTrusted') {
      throw ("Signing {0} failed: {1} {2}" -f $f, $sig.Status, $sig.StatusMessage)
    }
    Write-Host ("    signed {0}" -f $f)
  }
  Export-Certificate -Cert $cert -FilePath $cer -Type CERT | Out-Null

  if ($PrepareOnly) {
    Write-Host ''
    Write-Host "Prepared only (-PrepareOnly). The signed package is in $pkg. Nothing was installed."
    Write-Host "To install this driver later, run driver\install-dev.ps1 -Stage $stageName elevated."
    exit 0
  }

  Step 4 'Installing and checking the relay for your account'
  $shell = (Get-Process -Id $PID).Path
  $args4 = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f (Join-Path $root 'elevated.ps1')),
             '-Script', ('"{0}"' -f (Join-Path $root 'driver\install-dev.ps1')), '-Log', ('"{0}"' -f $log), '-Stage', $stageName)
  if ($created) { $args4 += '-CreatedSigningKey' }
  if ($SkipRestorePoint) { $args4 += '-SkipRestorePoint' }
  $result = @{ Code = 1 }
  & (Join-Path $root 'scripts\install-relay.ps1') -NoStart:$NoStart -DriverStep {
    Step 5 'Installing the driver (Windows will ask for administrator rights)'
    $p = Start-Process -FilePath $shell -Verb RunAs -ArgumentList $args4 -Wait -PassThru
    $result.Code = $p.ExitCode
    if (Test-Path $log) { Get-Content $log -ErrorAction Continue | Out-Host }
    if ($result.Code -notin 0,3010) { throw "Driver installation failed (exit $($result.Code)). See $log" }
  }
  if ($result.Code -eq 3010) { Write-Warning 'Reboot to finish installation.'; exit 3010 }
  Write-Host 'Installed. To remove, run uninstall.cmd.'
  exit 0
} catch {
  # Keep the log and the signing key. Remove only this attempt's staged files.
  foreach ($path in $cer, (Join-Path $pkg 'SbppMonFilter.inf'), (Join-Path $pkg 'SbppMonFilter.sys'), (Join-Path $pkg 'SbppMonFilter.cat')) {
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -ErrorAction Continue }
  }
  if ($created) { Write-Warning "Signing key $($cert.Thumbprint) retained in CurrentUser\My." }
  throw
}
