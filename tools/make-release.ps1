<#
.SYNOPSIS
  Builds a release package: dist\studio-display-brightness-<version>.zip.

.DESCRIPTION
  Not elevated. Builds the relay (build.ps1) and the driver (driver\build-driver.ps1
  -Unsigned), then lays out a folder a user can extract and install from without any
  build tools:

    install.cmd, uninstall.cmd, install.ps1, uninstall.ps1, elevated.ps1, README.txt, LICENSE
    bin\sdb-relay.exe
    driver\package\      SbppMonFilter.sys, .inf, .cat - none of them signed
    driver\*.ps1         common, install-dev, uninstall-dev, driver-status
    scripts\*.ps1        common, install-relay, uninstall-relay, light-sensor

  The driver ships unsigned on purpose. install.ps1 makes a certificate on the user's own
  PC and signs with that, so nobody has to trust a certificate from this project.

  Use INF DriverVer without a trailing .0, or the relay version if they differ. Needs the EWDK ISO (see build-driver.ps1).
#>
param([switch]$SkipBuild)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

if (-not $SkipBuild) {
  & (Join-Path $root 'build.ps1') | Out-Host
  & (Join-Path $root 'driver\build-driver.ps1') -Unsigned | Out-Host
}

$raw = Join-Path $root 'driver\out\unsigned\SbppMonFilter'
$exe = Join-Path $root 'bin\sdb-relay.exe'
foreach ($f in $exe, (Join-Path $raw 'SbppMonFilter.sys'), (Join-Path $raw 'SbppMonFilter.inf'), (Join-Path $raw 'SbppMonFilter.cat')) {
  if (-not (Test-Path $f)) { throw "missing $f - run without -SkipBuild" }
}
foreach ($f in 'SbppMonFilter.sys', 'SbppMonFilter.cat') {
  $status = (Get-AuthenticodeSignature (Join-Path $raw $f)).Status
  if ($status -ne 'NotSigned') { throw "$f in the unsigned package is signed ($status); it must ship unsigned" }
}

$inf = Get-Content (Join-Path $raw 'SbppMonFilter.inf') -Raw
if ($inf -notmatch '(?m)^DriverVer\s*=\s*[\d/]+\s*,\s*([\d.]+)') { throw 'no DriverVer in the INF' }
$driverVersion = $Matches[1]
$version = ($driverVersion -replace '\.0$', '')
$relayVersion = (Get-Item -LiteralPath $exe).VersionInfo.FileVersion
if ($relayVersion -notmatch '^\d+\.\d+\.\d+(\.\d+)?$') { throw 'Invalid relay VERSIONINFO' }
if ($version -ne $relayVersion) { $version = $relayVersion }
$header = Get-Content (Join-Path $root 'include\sbpp_bridge.h') -Raw
if ($header -notmatch '(?m)^#define\s+SBPP_BRIDGE_VERSION\s+(\d+)\b') { throw 'Missing bridge version' }
$protocol = [int]$Matches[1]
$commit = 'unknown'
if ((Get-Command git -ErrorAction SilentlyContinue) -and (Test-Path (Join-Path $root '.git'))) {
  $commit = git -C $root rev-parse --verify HEAD
  if ($LASTEXITCODE -ne 0 -or $commit -notmatch '^[0-9a-f]{40,64}$') { throw 'Cannot determine git commit' }
}
$name  = "studio-display-brightness-$version"
$dist  = Join-Path $root 'dist'
$stage = Join-Path $dist $name
$zip   = Join-Path $dist "$name.zip"

if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $stage, (Join-Path $stage 'bin'), (Join-Path $stage 'driver\package'), (Join-Path $stage 'scripts') | Out-Null

Copy-Item (Join-Path $root 'release\*') $stage
Copy-Item (Join-Path $root 'LICENSE') $stage
Copy-Item $exe (Join-Path $stage 'bin')
Copy-Item (Join-Path $raw '*') (Join-Path $stage 'driver\package')
foreach ($s in 'common.ps1', 'install-dev.ps1', 'uninstall-dev.ps1', 'driver-status.ps1') { Copy-Item (Join-Path $root "driver\$s") (Join-Path $stage 'driver') }
foreach ($s in 'common.ps1', 'install-relay.ps1', 'uninstall-relay.ps1', 'light-sensor.ps1') { Copy-Item (Join-Path $root "scripts\$s") (Join-Path $stage 'scripts') }

[ordered]@{
  productVersion = $version
  relayVersion = $relayVersion
  driverVersion = $driverVersion
  bridgeProtocolVersion = $protocol
  gitCommit = $commit
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $stage 'manifest.json') -Encoding Ascii

if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path $stage -DestinationPath $zip
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
"$hash  $name.zip" | Set-Content -LiteralPath (Join-Path $dist 'SHA256SUMS.txt') -Encoding Ascii

Write-Host ''
Write-Host "package: $zip"
Get-ChildItem $stage -Recurse -File | ForEach-Object { "  {0,-44} {1,9:N0} B" -f $_.FullName.Substring($stage.Length + 1), $_.Length }
"zip    : {0:N0} B  sha256 {1}" -f (Get-Item $zip).Length, $hash
