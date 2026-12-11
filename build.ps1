# Builds bin\sdb-relay.exe with the Visual Studio 2022 C++ tools.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = if (Test-Path $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath }
if (-not $vs) { throw 'Visual Studio C++ tools not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

New-Item -ItemType Directory -Force -Path (Join-Path $root 'bin'), (Join-Path $root 'obj') | Out-Null

# /W4 /WX: warnings are errors. /MT: no runtime DLLs to install alongside it.
$commit = 'unknown'
if ((Get-Command git -ErrorAction SilentlyContinue) -and (Test-Path (Join-Path $root '.git'))) {
    $sha = git -C $root rev-parse --verify HEAD 2>$null
    if ($LASTEXITCODE -eq 0 -and $sha -match '^[0-9a-f]{40,64}$') { $commit = $sha }
}
$rc = 'rc /nologo /fo obj\relay.res relay\relay.rc'
$cl = 'cl /nologo /utf-8 /DUNICODE /D_UNICODE /std:c++20 /EHsc /O2 /MT /W4 /WX /Iinclude ' +
      "/DSDB_COMMIT=$commit /Foobj\ /Febin\sdb-relay.exe relay\relay.cpp obj\relay.res /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED"
cmd /c "`"$vcvars`" >nul 2>&1 && cd /d `"$root`" && $rc && $cl"
if ($LASTEXITCODE -ne 0) { throw "Build failed ($LASTEXITCODE)." }
Get-Item (Join-Path $root 'bin\sdb-relay.exe') | Select-Object Name, Length, LastWriteTime
