@echo off
rem Runs install.ps1 without changing your PowerShell settings.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
set "result=%errorlevel%"
echo.
pause
exit /b %result%
