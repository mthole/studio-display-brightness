# Per-user setup only. Packaged shells can see a private Run key and AppData.
if (-not ('Sdb.Shell' -as [type])) {
    Add-Type -Namespace Sdb -Name Shell -MemberDefinition @'
[DllImport("kernel32.dll", CharSet=CharSet.Unicode)]
public static extern int GetCurrentPackageFullName(ref int len, System.Text.StringBuilder name);
[DllImport("kernel32.dll")]
public static extern uint WTSGetActiveConsoleSessionId();
'@
}
function Assert-Unpackaged {
    $len = 0
    if ([Sdb.Shell]::GetCurrentPackageFullName([ref]$len, $null) -ne 15700) {
        throw 'This packaged (MSIX) process may redirect HKCU and AppData. Use a normal, unpackaged PowerShell window or SSH.'
    }
}

$install = Join-Path $env:LOCALAPPDATA 'Programs\StudioDisplayBrightness'
$exe = Join-Path $install 'sdb-relay.exe'
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$runName = 'StudioDisplayBrightnessRelay'
$session = (Get-Process -Id $PID).SessionId
$userSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value

function Test-Desktop {
    return ($session -gt 0 -and $session -eq [Sdb.Shell]::WTSGetActiveConsoleSessionId() -and
            -not $env:SSH_CONNECTION -and -not $env:SSH_CLIENT -and [Environment]::UserInteractive)
}

function Show-StartupConflicts {
    $pattern = 'studio[\s_-]*brightness[\s_-]*(\+\+|plus[\s_-]*plus)'
    if (Test-Path $runKey) {
        $key = Get-Item $runKey
        foreach ($name in $key.GetValueNames()) {
            if ("$name $($key.GetValue($name))" -match $pattern) { Write-Warning "Conflicting Studio Brightness++ Run entry: $name" }
        }
    }
    foreach ($folder in 'Startup','CommonStartup') {
        $dir = [Environment]::GetFolderPath($folder)
        if ($dir -and (Test-Path -LiteralPath $dir)) {
            foreach ($link in (Get-ChildItem -LiteralPath $dir -Filter '*.lnk')) {
                $shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut($link.FullName)
                if ("$($link.Name) $($shortcut.TargetPath) $($shortcut.Arguments)" -match $pattern) {
                    Write-Warning "Conflicting Studio Brightness++ shortcut: $($link.FullName)"
                }
            }
        }
    }
}

function Get-RelayProcess {
    foreach ($p in (Get-CimInstance Win32_Process -Filter "Name='sdb-relay.exe'")) {
        $owner = Invoke-CimMethod -InputObject $p -MethodName GetOwnerSid
        if ($owner.ReturnValue -ne 0) { throw "Cannot determine owner of PID $($p.ProcessId)" }
        if ($owner.Sid -ne $userSid) { continue }
        # The stop event is per user. Don't signal it if another copy might own it.
        if ($p.ExecutablePath -ne $exe) { throw "Another relay is running at $($p.ExecutablePath). Quit it first." }
        $p
    }
}

function Get-RelayVersion([string]$Path) {
    $v = (Get-Item -LiteralPath $Path).VersionInfo
    return [version]::new($v.FileMajorPart, $v.FileMinorPart, $v.FileBuildPart, $v.FilePrivatePart)
}

function Stop-InstalledRelay {
    $running = @(Get-RelayProcess)
    if (-not $running) { return }
    $modern = (Get-RelayVersion $exe) -ge [version]'0.5'
    $timer = [Diagnostics.Stopwatch]::StartNew()
    if ($modern -or $session -in $running.SessionId) {
        $arguments = if ($modern) { 'stop --wait 10' } else { 'stop' }
        $stop = Start-Process -FilePath $exe -ArgumentList $arguments -NoNewWindow -Wait -PassThru
        if ($modern -and $stop.ExitCode -notin 0,3,7) { throw "Relay stop failed (exit $($stop.ExitCode))" }
        if ($stop.ExitCode -ne 0) { Write-Warning "Relay stop returned $($stop.ExitCode). Waiting for exit." }
    }
    foreach ($old in $running) {
        $process = Get-Process -Id $old.ProcessId -ErrorAction SilentlyContinue
        if (-not $process) { continue }
        if ($process.WaitForExit([int][Math]::Max(0L, 10000L - $timer.ElapsedMilliseconds))) { continue }
        $same = Get-RelayProcess | Where-Object { $_.ProcessId -eq $old.ProcessId -and $_.CreationDate -eq $old.CreationDate }
        if ($same -and -not $process.HasExited) {
            Write-Warning "Relay PID $($old.ProcessId) did not exit within 10 seconds. Forcing shutdown."
            Stop-Process -InputObject $process -Force
            if (-not $process.WaitForExit(3000)) { throw 'Relay is still running.' }
        }
    }
    if (Get-RelayProcess) { throw 'Relay restarted during shutdown.' }
}

function Start-InstalledRelay([bool]$RawMode, [bool]$AllowWaiting) {
    $arguments = if ($RawMode) { 'run --raw' } else { 'run' }
    $child = Start-Process -FilePath $exe -ArgumentList $arguments -PassThru
    $PSNativeCommandUseErrorActionPreference = $false
    for ($i = 0; $i -lt 12; ++$i) {
        Start-Sleep -Milliseconds 500
        if ($child.HasExited) { throw "Relay exited ($($child.ExitCode))" }
        $output = & $exe status --json | Out-String
        $rc = $LASTEXITCODE
        if ($rc -eq 0 -or ($AllowWaiting -and $rc -in 4,5)) {
            $status = $output | ConvertFrom-Json
            if (-not $status.relay.running -or $status.relay.sessionId -ne $session) { throw 'Wrong relay session.' }
            if ($rc -eq 4 -and $null -eq $status.panel.present) { continue } # still starting
            $running = @(Get-RelayProcess)
            if ($running.Count -ne 1 -or $running[0].ProcessId -ne $child.Id -or $running[0].SessionId -ne $session) {
                throw 'Relay path, owner or session check failed.'
            }
            Write-Host $output.Trim()
            return
        }
        if ($rc -notin 4,5,7) { break }
    }
    throw "Relay status failed (exit $rc): $output"
}
