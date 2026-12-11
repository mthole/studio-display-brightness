# Builds bin\relay-tests.exe with the Visual Studio 2022 C++ tools.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = if (Test-Path $vswhere) { & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath }
if (-not $vs) { throw 'Visual Studio C++ tools not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

New-Item -ItemType Directory -Force -Path (Join-Path $root 'bin'), (Join-Path $root 'obj') | Out-Null

# /W4 /WX: warnings are errors. /MT: no runtime DLLs to install alongside it.
$cl = 'cl /nologo /utf-8 /std:c++20 /EHsc /O2 /MT /W4 /WX /Irelay /Foobj\ /Febin\relay-tests.exe tests\relay-tests.cpp'
cmd /c "`"$vcvars`" >nul 2>&1 && cd /d `"$root`" && $cl"
if ($LASTEXITCODE -ne 0) { throw "Test build failed ($LASTEXITCODE)." }
