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
# StampInfInBuild=false: the kit packages do not put stampinf.exe where the build looks for
# it, so the INF is stamped below instead (step 3b). The EWDK route lets the build do it.
# ApiValidator_Enable=false: the packages also lack ApiValidator.exe, the post-build check that
# a Universal driver only calls allowed APIs. The EWDK route still runs it.
& $msbuild $proj /nologo /t:Rebuild "/p:Configuration=$Configuration" /p:Platform=x64 /p:StampInfInBuild=false /p:ApiValidator_Enable=false /v:minimal /fl "/flp:logfile=$log;verbosity=normal"
if ($LASTEXITCODE -ne 0) { throw "msbuild failed (exit $LASTEXITCODE) - see $log" }

$buildDir = Join-Path $projDir "x64\$Configuration"
$sys = Get-ChildItem $buildDir -Recurse -Filter 'SbppMonFilter.sys' | Select-Object -First 1
if (-not $sys) { throw "SbppMonFilter.sys not found under $buildDir" }

# --- 3. Kit tools ----------------------------------------------------------------
function Find-KitTool([string]$name) {
  $hit = Get-ChildItem $packages -Recurse -Filter $name -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -match '\\(x86|x64)\\' } | Sort-Object FullName | Select-Object -First 1
  if (-not $hit) { throw "$name not found under $packages" }
  $hit.FullName
}
$inf2cat  = Find-KitTool 'Inf2Cat.exe'
$infverif = Find-KitTool 'InfVerif.exe'

# --- 3b. Stamp the INF -----------------------------------------------------------
# What stampinf does for this INF in the EWDK build: the KMDF version the project names,
# and DriverVer with today's date and the project's version.
$projText = Get-Content $proj -Raw
if ($projText -notmatch '<KMDF_VERSION_MAJOR>(\d+)</KMDF_VERSION_MAJOR>') { throw 'KMDF_VERSION_MAJOR not found in the project' }
$kmdf = $Matches[1]
if ($projText -notmatch '<KMDF_VERSION_MINOR>(\d+)</KMDF_VERSION_MINOR>') { throw 'KMDF_VERSION_MINOR not found in the project' }
$kmdf = "$kmdf.$($Matches[1])"
if ($projText -notmatch '<TimeStamp>([\d.]+)</TimeStamp>') { throw 'the INF TimeStamp (driver version) was not found in the project' }
$version = $Matches[1]
$date    = (Get-Date).ToString('MM/dd/yyyy', [Globalization.CultureInfo]::InvariantCulture)

$infText = Get-Content (Join-Path $projDir 'SbppMonFilter.inf') -Raw
if ($infText -notmatch '\$KMDFVERSION\$') { throw 'the source INF has no $KMDFVERSION$ placeholder' }
$infText = $infText.Replace('$KMDFVERSION$', $kmdf)
$infText = [regex]::Replace($infText, '(?m)^DriverVer\s*=.*$', "DriverVer = $date,$version")
$infText = ($infText -replace "`r?`n", "`r`n").TrimEnd() + "`r`n"
Write-Host "INF stamped: KMDF $kmdf, DriverVer $date,$version"

# --- 4. Lay out the unsigned package, check the INF --------------------------------
if (Test-Path $raw) { Get-ChildItem $raw -File | ForEach-Object { [IO.File]::Delete($_.FullName) } }
New-Item -ItemType Directory -Force -Path $raw | Out-Null
Copy-Item $sys.FullName (Join-Path $raw 'SbppMonFilter.sys')
$inf = Join-Path $raw 'SbppMonFilter.inf'
[IO.File]::WriteAllText($inf, $infText, [Text.Encoding]::ASCII)

& $infverif /v $inf | Out-Host
if ($LASTEXITCODE -ne 0) { throw "InfVerif failed on the stamped INF (exit $LASTEXITCODE)" }
& $inf2cat /driver:$raw /os:10_X64 /uselocaltime | Out-Host
if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed (exit $LASTEXITCODE)" }

Write-Host ''
Write-Host "unsigned package: $raw"
Get-ChildItem $raw -File | ForEach-Object {
  "  {0,-20} {1,8:N0} B  sha256 {2}" -f $_.Name, $_.Length, (Get-FileHash $_.FullName -Algorithm SHA256).Hash
}
Write-Host 'BUILD OK'
