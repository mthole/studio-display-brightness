#Requires -RunAsAdministrator
# Run elevated, locally or over SSH. Leave trust in place until a clean check,
# including after any reboot Windows requests.
param([hashtable]$Outcome = @{}, [switch]$RemoveCertificate, [switch]$RemoveSigningKey)
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell to read the machine installation record.' }
if ($RemoveSigningKey) {
  . "$PSScriptRoot\..\scripts\common.ps1"
  Assert-Unpackaged
}
$PSNativeCommandUseErrorActionPreference = $false
. "$PSScriptRoot\common.ps1"

function Get-OriginalBrightness($m) {
  $old = $state.Monitors | Where-Object { $_.Id -eq $m.Id }
  if ($old) { return $old.Brightness }
  # Legacy install or first attached after staging. The INF only writes DWORD 3.
  $original = $before | Where-Object Id -eq $m.Id
  if (-not $original) { $original = $m }
  if (-not $cleanLegacyValue -or $original.Brightness -ne 3) { return $original.Brightness }
}

function Test-SbppRemovalComplete {
  if (Get-SbppPackages) { throw 'SbppMonFilter is still in the driver store.' }
  $current = @(Get-SbppMonitors)
  foreach ($m in $current) {
    if ($m.Lower -contains 'SbppMonFilter' -or $m.Upper -contains 'SbppMonFilter') {
      throw "Filter still registered on $($m.Id)"
    }
    if ($m.Present -and (Test-SbppStack $m)) { throw "Filter still loaded on $($m.Id)" }
    if ($m.Brightness -ne (Get-OriginalBrightness $m)) { throw "BrightnessControl not restored on $($m.Id)" }
  }
  foreach ($old in (@($state.Monitors) + $before)) {
    $now = $current | Where-Object Id -eq $old.Id
    if ($old.Driver -and $old.Driver -ne $now.Driver -and
        (Test-Path -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$($old.Driver)")) {
      throw "Cannot verify the former monitor key for $($old.Id)"
    }
  }
  if ((Test-Path $serviceKey) -or (Get-CimInstance Win32_SystemDriver -Filter "Name='SbppMonFilter'")) {
    return $false
  }
  return $true
}

$state = Read-SbppState
$before = @(Get-SbppMonitors)
$packages = @(Get-SbppPackages)
$cleanLegacyValue = -not $state -or $packages.Count -gt 0 -or $state.Active
$reboot = $false
foreach ($p in $packages) {
  if (Invoke-Pnp @('/delete-driver', $p.Driver, '/uninstall')) { $reboot = $true }
}
if (-not $reboot -and (Get-SbppPackages)) { throw 'Package removal did not complete.' }

# Clear the filter registrations even when the package deletion waits for a reboot: a
# filter value naming a driver that is gone after the reboot would fail the monitor.
foreach ($m in (Get-SbppMonitors)) {
  foreach ($which in 'Upper', 'Lower') {
    if ($m.$which -contains 'SbppMonFilter') {
      [void][SbppDevReg]::RemoveFilter($monitorClass, $m.Id, 'SbppMonFilter', ($which -eq 'Upper'))
    }
  }
  Restore-Brightness $m (Get-OriginalBrightness $m)
  if ($m.Present -and (Invoke-Pnp @('/restart-device', $m.Id))) { $reboot = $true }
}
if ($reboot) {
  Write-Warning 'Reboot and run removal again to check the monitor stacks. Keep test signing on.'
  $Outcome.Code = 3010
  exit 3010
}
if ($before.Present -contains $true) { Start-Sleep -Seconds 2 }
if (-not (Test-SbppRemovalComplete)) {
  # Only delete the service after its registrations and active stacks are clean.
  & sc.exe delete SbppMonFilter | Out-Host
  $rc = $LASTEXITCODE
  if ($rc -notin 0, 1060, 1072) { throw "sc delete failed (exit $rc)" }
  if ($rc -eq 1072 -or -not (Test-SbppRemovalComplete)) {
    Write-Warning 'Service deletion pending. Keep test signing on, reboot and run removal again.'
    $Outcome.Code = 3010
    exit 3010
  }
}
Restart-SbppDes

if ($RemoveCertificate -or $RemoveSigningKey) {
  if (-not $state) {
    Write-Warning "No install record. Falling back to subject '$certSubject'. This may include older certificates."
    $legacy = foreach ($store in $stores) {
      foreach ($c in (Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $certSubject)) {
        [pscustomobject]@{ Thumbprint = $c.Thumbprint; Added = @($store) }
      }
    }
    if ($RemoveCertificate) { Remove-SbppTrust $legacy }
  } elseif ($RemoveCertificate) {
    Remove-SbppTrust $state.Certs
    foreach ($c in $state.Certs) { $c.Added = @() }
  }
  if ($RemoveSigningKey) {
    foreach ($c in (Get-ChildItem Cert:\CurrentUser\My | Where-Object Subject -eq $certSubject)) {
      if (-not $state -or $c.Thumbprint -in $state.Certs.Thumbprint) {
        Remove-Item -LiteralPath $c.PSPath -DeleteKey
      }
    }
  }
}
if ($state) {
  $state.Active = $false
  $state.Monitors = @()
  Save-SbppState $state
}
Write-Host 'Driver removal verified. To turn test signing off, run bcdedit /set testsigning off and reboot.'
$Outcome.Code = 0
exit 0
