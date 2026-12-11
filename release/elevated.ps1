#Requires -RunAsAdministrator
<#
  Runs one of the driver scripts elevated and keeps a log of what it printed, so the
  ordinary window that started it can show the output after the elevated one closes.
  Used by install.ps1 and uninstall.ps1; not meant to be run by hand.
#>
param(
  [Parameter(Mandatory)][string]$Script,
  [Parameter(Mandatory)][string]$Log,
  [switch]$SkipRestorePoint,
  [switch]$RemoveCertificate,
  [switch]$CreatedSigningKey,
  [string]$Stage
)
$ErrorActionPreference = 'Stop'
$outcome = @{ Code = 1 }
$pass = @{ Outcome = $outcome }
if ($SkipRestorePoint)  { $pass.SkipRestorePoint = $true }
if ($RemoveCertificate) { $pass.RemoveCertificate = $true }
if ($CreatedSigningKey) { $pass.CreatedSigningKey = $true }
if ($Stage)             { $pass.Stage = $Stage }

$code = 1
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Log) | Out-Null
Start-Transcript -Path $Log -Force | Out-Null
try {
  # Only a verified result from the driver script can change the default failure.
  & $Script @pass
  if ($outcome.Code -in 0,3010) { $code = $outcome.Code }
} catch {
  Write-Host ("ERROR: {0}" -f $_.Exception.Message)
} finally {
  Stop-Transcript -ErrorAction Continue | Out-Null
}
exit $code
