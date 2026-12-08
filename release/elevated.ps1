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
  [switch]$RemoveCertificate
)
$ErrorActionPreference = 'Continue'
$pass = @{}
if ($SkipRestorePoint)  { $pass['SkipRestorePoint']  = $true }
if ($RemoveCertificate) { $pass['RemoveCertificate'] = $true }

$code = 0
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Log) | Out-Null
Start-Transcript -Path $Log -Force | Out-Null
try {
  & $Script @pass
  if ($LASTEXITCODE) { $code = $LASTEXITCODE }
} catch {
  Write-Host ("ERROR: {0}" -f $_.Exception.Message)
  $code = 1
} finally {
  Stop-Transcript | Out-Null
}
# Drop the transcript's own header and footer; keep what the script printed.
$lines = Get-Content $Log
$stars = @(0..($lines.Count - 1) | Where-Object { $lines[$_] -match '^\*{10,}$' })
if ($stars.Count -ge 3) { $lines[($stars[1] + 1)..($stars[2] - 1)] | Set-Content $Log }
exit $code
