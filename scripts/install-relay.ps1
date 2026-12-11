# Install for this account. -Upgrade keeps the current login policy and saves
# sdb-relay.prev.exe. -NoStart (also automatic over SSH) leaves startup to the desktop.
# The release installer supplies DriverStep so a failed elevation or driver install
# can put back the relay without another administrator prompt.
param(
    [switch]$NoAutostart,
    [switch]$Raw,
    [switch]$NoStart,
    [switch]$Upgrade,
    [scriptblock]$DriverStep
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"

function Get-VerifiedRelayVersion([string]$stage, [string]$hash) {
    $version = Get-RelayVersion $stage
    if ($version -lt [version]'0.5' -or (Get-FileHash -LiteralPath $stage).Hash -ne $hash) {
        throw 'Staged relay failed version or hash verification.'
    }
    return $version
}

Assert-Unpackaged
Show-StartupConflicts

$built = Join-Path (Split-Path -Parent $PSScriptRoot) 'bin\sdb-relay.exe'
$hadExe = Test-Path -LiteralPath $exe -PathType Leaf
if ($Upgrade -and -not $hadExe) { throw "No installed relay at $exe. Run without -Upgrade first." }
$oldVersion = if ($hadExe) { Get-RelayVersion $exe }
$running = @(Get-RelayProcess)
$key = if (Test-Path $runKey) { Get-Item $runKey }
$oldRun = if ($key) { $key.GetValue($runName, $null, 'DoNotExpandEnvironmentNames') }
$kind = if ($null -ne $oldRun) { $key.GetValueKind($runName) }
if ($kind -and $kind -notin 'String','ExpandString') { throw "Unexpected Run value type $kind" }
if ($Upgrade) {
    if ($null -eq $oldRun) { $NoAutostart = $true }
    if (-not $PSBoundParameters.ContainsKey('Raw')) { $Raw = $oldRun -match '--raw' }
}
$command = '"{0}"' -f $exe
if ($Raw) { $command += ' run --raw' }
$canStart = -not $NoStart -and (Test-Desktop)
$allowWaiting = $null -ne $DriverStep -or -not (Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'DISPLAY\APPAE3A*' })
$hash = (Get-FileHash -LiteralPath $built).Hash
$stage = Join-Path $install ("relay-{0}.exe" -f [guid]::NewGuid())
$prev = Join-Path $install 'sdb-relay.prev.exe'
# Preserve an earlier .prev too, until both halves of a release install commit.
$backup = "$stage.old"
$savedPrev = $false
$replaced = $loginChanged = $stopping = $false
New-Item -ItemType Directory -Force -Path $install | Out-Null
try {
    Copy-Item -LiteralPath $built -Destination $stage
    $version = Get-VerifiedRelayVersion $stage $hash
    Write-Host "$exe  $oldVersion -> $version"
    $stopping = $true
    Stop-InstalledRelay
    if ($hadExe) {
        if (Test-Path -LiteralPath $prev) {
            [IO.File]::Move($prev, $backup)
            $savedPrev = $true
        }
        [IO.File]::Replace($stage, $exe, $prev)
    }
    else { [IO.File]::Move($stage, $exe) }
    $replaced = $true
    if ((Get-FileHash -LiteralPath $exe).Hash -ne $hash) { throw 'Installed relay differs from the build.' }

    $loginChanged = $true
    if ($NoAutostart) {
        if ($null -ne $oldRun) { Remove-ItemProperty $runKey -Name $runName }
        $command = $null
    } else {
        if (-not $key) { New-Item $runKey -Force | Out-Null }
        New-ItemProperty $runKey -Name $runName -Value $command -PropertyType String -Force | Out-Null
    }
    $actual = if (Test-Path $runKey) { (Get-Item $runKey).GetValue($runName) }
    if ($actual -ne $command) { throw 'Login entry verification failed.' }
    if ($canStart) { Start-InstalledRelay ([bool]$Raw) $allowWaiting }
    else {
        Write-Host ('Start from desktop PowerShell: & "{0}" run{1}' -f $exe, $(if ($Raw) { ' --raw' }))
    }
    if ($DriverStep) { & $DriverStep }
} catch {
    $failure = $_
    if ($loginChanged) {
        try {
            if ($null -ne $oldRun) {
                New-ItemProperty $runKey -Name $runName -Value $oldRun -PropertyType $kind -Force | Out-Null
            } elseif ((Test-Path $runKey) -and $runName -in (Get-Item $runKey).GetValueNames()) {
                Remove-ItemProperty $runKey -Name $runName
            }
        } catch { Write-Warning "Could not restore the login entry: $_" }
    }
    try {
        if ($replaced) {
            Stop-InstalledRelay
            if ($hadExe) { [IO.File]::Replace($prev, $exe, $stage) }
            else { Remove-Item -LiteralPath $exe }
        }
        if ($savedPrev) { [IO.File]::Move($backup, $prev) }
        if ($stopping -and $running -and -not (Get-RelayProcess)) {
            if ($canStart -and $session -in $running.SessionId) {
                $arguments = if ($running[0].CommandLine -match '--raw') { 'run --raw' } else { 'run' }
                $child = Start-Process -FilePath $exe -ArgumentList $arguments -PassThru
                Start-Sleep -Milliseconds 500
                $restored = @(Get-RelayProcess)
                if ($restored.Count -ne 1 -or $restored[0].ProcessId -ne $child.Id -or $restored[0].SessionId -ne $session) {
                    throw 'Could not verify the previous relay after restarting it.'
                }
            } else { Write-Warning "Start the previous relay from your desktop: $exe" }
        }
    } catch { throw "Install failed ($failure). Relay rollback failed: $_ Check $prev and $backup." }
    throw $failure
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -ErrorAction Continue -Force }
}
if ($savedPrev) { Remove-Item -LiteralPath $backup -Force -ErrorAction Continue }
