<#
.SYNOPSIS
  Builds the SbppMonFilter driver with the driver kit from NuGet packages, unsigned.

.DESCRIPTION
  The route CI uses, and the one for a PC without the 19 GB EWDK ISO. Needs Visual Studio
  2022 or its Build Tools with the C++ workload, and nuget.exe on the PATH. Not elevated.

  It restores the Windows SDK and driver kit into driver\packages (git-ignored), builds
  the KMDF project, checks the INF and writes the same unsigned package that
  build-driver.ps1 -Unsigned does:

    driver\out\unsigned\SbppMonFilter\   SbppMonFilter.sys, .inf, .cat - none of them signed

  tools\make-release.ps1 -SkipBuild turns that into the release zip. Nothing here signs
  anything: the release installer signs on the user's own PC. For a signed package to
  install on this PC, use build-driver.ps1 (EWDK) and install-dev.ps1.
#>
param(
  [ValidateSet('Release','Debug')]
  [string]$Configuration = 'Release'
)
$ErrorActionPreference = 'Stop'

$here     = Split-Path -Parent $MyInvocation.MyCommand.Path
$projDir  = Join-Path $here 'SbppMonFilter'
$proj     = Join-Path $projDir 'SbppMonFilter.vcxproj'
$packages = Join-Path $here 'packages'
$out      = Join-Path $here 'out'
$raw      = Join-Path $out 'unsigned\SbppMonFilter'
$log      = Join-Path $out 'msbuild-nuget.log'
New-Item -ItemType Directory -Force -Path $out | Out-Null

# --- 1. Kit packages -----------------------------------------------------------
$nuget = Get-Command nuget -ErrorAction SilentlyContinue
if (-not $nuget) { throw 'nuget.exe is not on the PATH. Get it from https://www.nuget.org/downloads, or use build-driver.ps1 with the EWDK ISO.' }
Write-Host 'restoring the SDK and driver kit packages (a few hundred MB the first time)'
& $nuget.Source restore (Join-Path $here 'packages.config') -PackagesDirectory $packages -NonInteractive | Out-Host
if ($LASTEXITCODE -ne 0) { throw "nuget restore failed (exit $LASTEXITCODE)" }
$wdk = Get-ChildItem $packages -Directory -Filter 'Microsoft.Windows.WDK.x64.*' | Select-Object -First 1
if (-not $wdk -or -not (Test-Path (Join-Path $wdk.FullName 'build\native\Microsoft.Windows.WDK.x64.props'))) {
  throw "the driver kit package did not restore as expected under $packages"
}
Write-Host ("kit: {0}" -f $wdk.Name)

# --- 2. Build --------------------------------------------------------------------
$msbuild = (Get-Command msbuild -ErrorAction SilentlyContinue).Source
if (-not $msbuild) {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
  if (Test-Path $vswhere) { $msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\amd64\MSBuild.exe' | Select-Object -First 1 }
}
if (-not $msbuild) { throw 'MSBuild not found. Install Visual Studio 2022 or its Build Tools with the C++ workload.' }
Write-Host "building $Configuration|x64 with $msbuild"
& $msbuild $proj /nologo /t:Rebuild "/p:Configuration=$Configuration" /p:Platform=x64 /v:minimal /fl "/flp:logfile=$log;verbosity=normal"
if ($LASTEXITCODE -ne 0) { throw "msbuild failed (exit $LASTEXITCODE) - see $log" }

# The stamped INF is the one whose $KMDFVERSION$ placeholder was replaced.
$buildDir = Join-Path $projDir "x64\$Configuration"
$sys = Get-ChildItem $buildDir -Recurse -Filter 'SbppMonFilter.sys' | Select-Object -First 1
$inf = Get-ChildItem $buildDir -Recurse -Filter 'SbppMonFilter.inf' |
       Where-Object { (Get-Content $_.FullName -Raw) -notmatch '\$KMDFVERSION\$' } | Select-Object -First 1
if (-not $sys) { throw "SbppMonFilter.sys not found under $buildDir" }
if (-not $inf) { throw "stamped SbppMonFilter.inf not found under $buildDir" }

# --- 3. Kit tools ----------------------------------------------------------------
function Find-KitTool([string]$name) {
  $hit = Get-ChildItem $packages -Recurse -Filter $name -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -match '\\(x86|x64)\\' } | Sort-Object FullName | Select-Object -First 1
  if (-not $hit) { throw "$name not found under $packages" }
  $hit.FullName
}
$inf2cat  = Find-KitTool 'Inf2Cat.exe'
$infverif = Find-KitTool 'InfVerif.exe'

# --- 4. Check the INF, lay out the unsigned package --------------------------------
& $infverif /v $inf.FullName | Out-Host
if ($LASTEXITCODE -ne 0) { throw "InfVerif failed on the stamped INF (exit $LASTEXITCODE)" }

if (Test-Path $raw) { Get-ChildItem $raw -File | ForEach-Object { [IO.File]::Delete($_.FullName) } }
New-Item -ItemType Directory -Force -Path $raw | Out-Null
Copy-Item $sys.FullName (Join-Path $raw 'SbppMonFilter.sys')
Copy-Item $inf.FullName (Join-Path $raw 'SbppMonFilter.inf')
& $inf2cat /driver:$raw /os:10_X64 /uselocaltime | Out-Host
if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed (exit $LASTEXITCODE)" }

Write-Host ''
Write-Host "unsigned package: $raw"
Get-ChildItem $raw -File | ForEach-Object {
  "  {0,-20} {1,8:N0} B  sha256 {2}" -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash
}
Write-Host 'BUILD OK'
