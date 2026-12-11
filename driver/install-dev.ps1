#Requires -RunAsAdministrator
# Trust and install the test package. With no display attached, leave it staged.
# Undo with uninstall-dev.ps1 -RemoveCertificate.
param([hashtable]$Outcome = @{}, [switch]$SkipRestorePoint, [switch]$CreatedSigningKey,
      [ValidatePattern('^stage-[0-9a-f-]{36}$')][string]$Stage)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$out = Join-Path $here 'out'
if ($Stage) { $out = Join-Path $out $Stage }
$pkg  = Join-Path $out 'SbppMonFilter'
$inf  = Join-Path $pkg 'SbppMonFilter.inf'
$cer  = Join-Path $out 'SbppMonFilter-test.cer'
$sys = Join-Path $pkg 'SbppMonFilter.sys'
$cat = Join-Path $pkg 'SbppMonFilter.cat'
foreach ($p in $inf, $cer, $sys, $cat) {
  if (-not (Test-Path $p)) { throw "missing $p - run build-driver.ps1 first" }
}

function Step([int]$n, [string]$text) {
  Write-Host ''
  Write-Host ("[{0}] {1}" -f $n, $text) -ForegroundColor Cyan
}

Step 1 'Checking this boot, the package and the previous installation'
$opts = Get-ItemPropertyValue 'HKLM:\SYSTEM\CurrentControlSet\Control' SystemStartOptions
if ($opts -notmatch 'TESTSIGNING') { throw 'Test signing must be enabled for this boot. No boot settings changed.' }
if ($env:PROCESSOR_ARCHITECTURE -ne 'AMD64') { throw 'Use 64-bit PowerShell on x64 Windows.' }
$c = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $cer
if ($c.Subject -ne $certSubject -or $c.NotAfter -lt (Get-Date)) { throw 'Unexpected or expired test certificate.' }
foreach ($file in $sys, $cat) {
  $sig = Get-AuthenticodeSignature -LiteralPath $file
  if ($sig.SignerCertificate.Thumbprint -ne $c.Thumbprint -or $sig.Status -notin 'Valid','UnknownError','NotTrusted') {
    throw "Bad signature or unexpected signer on $file"
  }
}

$packages = @(Get-SbppPackages)
$hadService = Test-Path $serviceKey
$before = @(Get-SbppMonitors)
$attached = @($before | Where-Object { $_.Present -and (Test-SbppStack $_) })
$previous = Read-SbppState
$state = if ($previous) { Read-SbppState } else { [pscustomobject]@{ Version = 1; Active = $true; Monitors = @(); Certs = @() } }
# An earlier, completed uninstall may have retained its signing key. Don't
# carry those keys into a new installation unless we still own machine trust.
if (-not $state.Active) { $state.Certs = @($state.Certs | Where-Object { $_.Added.Count }) }
$state.Active = $true
foreach ($m in $before) {
  if ($m.Id -in $state.Monitors.Id) { continue }
  $value = $m.Brightness
  if ($packages -and $value -eq 3) { $value = $null } # earlier INF, no saved baseline
  $state.Monitors += [pscustomobject]@{ Id = $m.Id; Driver = $m.Driver; Brightness = $value }
}
$present = @($stores | Where-Object { Test-Path -LiteralPath "Cert:\LocalMachine\$_\$($c.Thumbprint)" })
$record = [pscustomobject]@{
  Thumbprint = $c.Thumbprint; Present = $present; Added = @(); Created = [bool]$CreatedSigningKey
}
$state.Certs += $record
$hash = (Get-FileHash -LiteralPath $inf).Hash

# --- 2. Restore point ---------------------------------------------------------
Step 2 'Creating a System Restore point'
if ($SkipRestorePoint) {
  Write-Host '    skipped (-SkipRestorePoint)'
} else {
  $latest = { Get-CimInstance -Namespace root/default -ClassName SystemRestore -EA SilentlyContinue |
              Sort-Object SequenceNumber | Select-Object -Last 1 }
  $lastPoint = & $latest
  $r = Invoke-CimMethod -Namespace root/default -ClassName SystemRestore -MethodName CreateRestorePoint `
         -Arguments @{ Description = 'Before SbppMonFilter'; RestorePointType = [uint32]12; EventType = [uint32]100 }
  if ($r.ReturnValue -ne 0) {
    throw ("CreateRestorePoint returned {0}. Check System Protection on C:, or rerun with -SkipRestorePoint." -f $r.ReturnValue)
  }
  $after = & $latest
  if ($after -and (-not $lastPoint -or $after.SequenceNumber -ne $lastPoint.SequenceNumber)) {
    Write-Host ("    created restore point #{0}: {1}" -f $after.SequenceNumber, $after.Description)
  } elseif ($after) {
    Write-Host ("    Windows created no new point (it allows one per 24 h). Latest is #{0}: {1} ({2})" -f
                $after.SequenceNumber, $after.Description, $after.CreationTime) -ForegroundColor Yellow
  } else {
    Write-Host '    no restore points found - System Protection may be off for C:' -ForegroundColor Yellow
  }
}

# Keep prior ownership on reinstall. Rollback only undoes this attempt.
$attempted = $false
try {
  Step 3 "Trusting $($c.Thumbprint)"
  foreach ($store in $stores) {
    if ($store -in $present) { continue }
    $record.Added += $store
    Save-SbppState $state
    Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
    if (-not (Test-Path "Cert:\LocalMachine\$store\$($c.Thumbprint)")) { throw "Import failed in $store" }
  }
  Save-SbppState $state
  foreach ($file in $sys, $cat) {
    $sig = Get-AuthenticodeSignature -LiteralPath $file
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Thumbprint -ne $c.Thumbprint) { throw "Cannot verify $file" }
  }

  Step 4 'Installing the driver package'
  $attempted = $true
  $reboot = Invoke-Pnp @('/add-driver', $inf, '/install')
  $installed = Get-SbppPackages | Where-Object {
    $dir = Split-Path -Parent $_.OriginalFileName
    (Get-FileHash -LiteralPath $_.OriginalFileName).Hash -eq $hash -and
      (Get-AuthenticodeSignature -LiteralPath (Join-Path $dir 'SbppMonFilter.cat')).SignerCertificate.Thumbprint -eq $c.Thumbprint
  }
  if (-not $installed) { throw 'Could not verify the staged INF and catalog signer.' }
  if ($reboot) {
    Write-Warning 'Reboot to finish installation, then check driver-status.ps1.'
    $Outcome.Code = 3010
    exit 3010
  }

  Step 5 'Checking the attached monitors'
  $connected = @(Get-SbppMonitors | Where-Object Present)
  if (-not $connected) { Write-Host 'Driver staged. Waiting for a Studio Display.' }
  foreach ($m in $connected) {
    if ($m.Status -ne 'OK' -or $m.Brightness -ne 3 -or -not (Test-SbppStack $m)) {
      throw "Driver did not attach correctly to $($m.Id)"
    }
  }
  if ($connected) { Restart-SbppDes }
} catch {
  $failure = $_
  Write-Warning "Installation failed: $failure. Restoring the previous configuration."
  try {
    if ($attempted) {
      foreach ($p in (Get-SbppPackages)) {
        if ($p.Driver -in $packages.Driver) { continue }
        if ((Get-FileHash -LiteralPath $p.OriginalFileName).Hash -ne $hash) {
          throw "Another package appeared during installation: $($p.Driver)"
        }
        if (Invoke-Pnp @('/delete-driver', $p.Driver, '/uninstall')) { throw 'Rollback needs a reboot.' }
      }
      $remaining = @(Get-SbppPackages)
      if ($remaining.Count -ne $packages.Count -or ($remaining | Where-Object { $_.Driver -notin $packages.Driver })) {
        throw 'Driver store differs from the original snapshot.'
      }
      foreach ($m in (Get-SbppMonitors)) {
        $old = $before | Where-Object Id -eq $m.Id
        if (-not $old -and $packages) { continue }
        $changed = $m.Brightness -ne $old.Brightness
        if ($old -or $m.Brightness -eq 3) { Restore-Brightness $m $old.Brightness }
        foreach ($which in 'Upper','Lower') {
          if ($m.$which -contains 'SbppMonFilter' -and $old.$which -notcontains 'SbppMonFilter') {
            [void][SbppDevReg]::RemoveFilter($monitorClass, $m.Id, 'SbppMonFilter', ($which -eq 'Upper'))
            $changed = $true
          }
        }
        if ($m.Present -and ($changed -or (-not $packages -and (Test-SbppStack $m)))) {
          if (Invoke-Pnp @('/restart-device', $m.Id)) { throw 'Rollback needs a reboot.' }
        }
      }
      $restored = @(Get-SbppMonitors)
      foreach ($old in $before) {
        $m = $restored | Where-Object Id -eq $old.Id
        if (-not $m -or $m.Brightness -ne $old.Brightness -or
            ($m.Lower -join '|') -ne ($old.Lower -join '|') -or ($m.Upper -join '|') -ne ($old.Upper -join '|')) {
          throw "Monitor settings differ on $($old.Id)"
        }
      }
      foreach ($m in $restored) {
        if ($m.Present -and ((Test-SbppStack $m) -ne ($m.Id -in $attached.Id))) {
          throw "Driver stack differs on $($m.Id)"
        }
      }
      if (-not $hadService -and -not $packages -and (Test-Path $serviceKey)) {
        & sc.exe delete SbppMonFilter | Out-Host
        $rc = $LASTEXITCODE
        if ($rc -ne 0 -or (Test-Path $serviceKey)) { throw "Service cleanup incomplete (exit $rc)" }
      }
    }
    Remove-SbppTrust @($record)
    if ($previous) { Save-SbppState $previous }
    elseif (Test-Path $stateKey) {
      Remove-ItemProperty -LiteralPath $stateKey -Name DriverState
      $key = Get-Item -LiteralPath $stateKey
      if (-not $key.ValueCount -and -not $key.SubKeyCount) { Remove-Item -LiteralPath $stateKey }
    }
  } catch {
    throw "Install failed ($failure). Rollback incomplete: $_ Keep test signing on and check driver-status.ps1."
  }
  throw $failure
}
$Outcome.Code = 0
exit 0
