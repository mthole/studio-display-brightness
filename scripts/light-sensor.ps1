# Only needed if Apple's Boot Camp display drivers are installed: they claim the light sensor,
# and Windows' automatic brightness cannot see it until it is switched back.
#
# Switches the Studio Display's ambient light sensor (MI_08) between Apple's Boot Camp
# null driver (raw HID for apps) and Windows' own HID sensor class driver (Sensor API,
# which Windows' adaptive brightness reads). Run elevated.
#
#   -Action Switch      Windows' sensor driver onto the light sensor
#   -Action Revert      restore the binding saved by Switch
#   -Action RestartDes  restart the Display Enhancement Service (it reads capabilities at start)
#   -Action Status      report only
#
# Touches one device (HID\VID_05AC&PID_1114&MI_08). Nothing is removed from the driver store.
param(
    [Parameter(Mandatory)][ValidateSet('Switch', 'Revert', 'RestartDes', 'Status')] [string]$Action
)

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
Assert-Unpackaged
$here = Join-Path $env:LOCALAPPDATA 'StudioDisplayBrightness'
New-Item -ItemType Directory -Force -Path $here | Out-Null
$log = Join-Path $here ("log-{0}-{1}.txt" -f $Action.ToLower(), (Get-Date -Format 'HHmmss'))

$AlsHwId    = 'HID\VID_05AC&PID_1114&MI_08'
$binding = Join-Path $here 'sensor-binding.json'
$windows = 'sensorshidclassdriver.inf'

function Get-SensorDevice {
    $devices = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -match '^HID\\VID_05AC&PID_1114&MI_08(\\|&)' })
    if ($devices.Count -ne 1) { throw "Expected one Studio Display MI_08 sensor, found $($devices.Count)." }
    return $devices[0]
}

function Get-Sensor {
    $d = Get-SensorDevice
    $inf = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
    if ($inf -notmatch '^[\w.-]+\.inf$') { throw "Cannot determine the binding on $($d.InstanceId)" }
    [pscustomobject]@{ Id = $d.InstanceId; Inf = $inf; Status = $d.Status }
}

if (-not ('Sbpp.NewDev' -as [type])) {
    Add-Type -Namespace Sbpp -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevicesW(
    IntPtr hwndParent, string HardwareId, string FullInfPath, uint InstallFlags, out bool bRebootRequired);
'@
}

function Invoke-SensorUpdate([string]$path) {
    $reboot = $false
    $ok = [Sbpp.NewDev]::UpdateDriverForPlugAndPlayDevicesW([IntPtr]::Zero, $AlsHwId, $path, 1, [ref]$reboot)
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    [pscustomobject]@{ Ok = $ok; Error = $err; Reboot = $reboot }
}

function Install-Forced([string]$InfName) {
    if ($InfName -notmatch '^[\w.-]+\.inf$') { throw 'Invalid INF name.' }
    $path = Join-Path $env:windir "INF\$InfName"
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing $path" }
    $result = Invoke-SensorUpdate $path
    $ok = $result.Ok
    $err = $result.Error
    $reboot = $result.Reboot
    $script:needsReboot = $reboot
    Write-Host "UpdateDriverForPlugAndPlayDevices('$AlsHwId', '$path') -> ok=$ok lastError=$err rebootRequired=$reboot"
    return [bool]$ok
}

function Set-Binding([string]$InfName) {
    if ((Get-SensorDevice).InstanceId -ne $before.Id) { throw 'The selected sensor changed.' }
    if (-not (Install-Forced $InfName)) { throw "Could not install $InfName" }
    if ($script:needsReboot) { return }
    Start-Sleep -Seconds 3
    $after = Get-Sensor
    if ($after.Id -ne $before.Id -or $after.Inf -ne $InfName -or $after.Status -ne 'OK') {
        throw "Expected $InfName on $($before.Id), got $after"
    }
    Write-Host "Verified $after"
}

Start-Transcript -Path $log -Force | Out-Null
try {
    if ($Action -eq 'Status') {
        Get-Sensor
        Get-Service DisplayEnhancementService, SensorService, SensrSvc -ErrorAction SilentlyContinue
        return
    }
    $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $admin) { throw 'Run this action from an elevated shell.' }
    if ($Action -eq 'RestartDes') { Restart-Service DisplayEnhancementService -Force; return }

    $before = Get-Sensor
    $saved = if (Test-Path -LiteralPath $binding) { Get-Content -LiteralPath $binding -Raw | ConvertFrom-Json }
    if ($saved -and $saved.Id -ne $before.Id) { throw "Saved binding belongs to another sensor. Check $binding" }
    if ($Action -eq 'Switch') {
        if ($before.Inf -eq $windows -and $before.Status -eq 'OK') { Write-Host "Already using $windows"; return }
        if ($before.Inf -eq $windows) { throw "Sensor is not healthy: $before" }
        if ($saved -and $saved.Inf -ne $before.Inf) { throw "Existing rollback record differs. Check $binding" }
        $before | ConvertTo-Json | Set-Content -LiteralPath $binding -Encoding UTF8
        $target = $windows
    } elseif ($saved) {
        $target = $saved.Inf
    } else {
        # Older switches didn't leave a record. Only accept one Apple package.
        $apple = @(Get-WindowsDriver -Online | Where-Object { [IO.Path]::GetFileName($_.OriginalFileName) -eq 'AppleDisplayNull64.inf' })
        if ($apple.Count -ne 1) { throw 'No saved binding or unique AppleDisplayNull64.inf package.' }
        $target = $apple[0].Driver
    }
    $script:needsReboot = $false
    try {
        if ($before.Inf -ne $target) { Set-Binding $target }
        elseif ($before.Status -ne 'OK') { throw "Sensor is not healthy: $before" }
    } catch {
        $failure = $_
        if (-not $script:needsReboot) {
            # A failed switch can leave MI_08 with no readable INF. Check the
            # instance again before restoring, even when the binding is missing.
            $current = try { Get-Sensor } catch { $null }
            if (-not $current -or $current.Inf -ne $before.Inf -or $current.Status -ne $before.Status) {
                Write-Warning "Restoring $($before.Inf)"
                try { Set-Binding $before.Inf }
                catch { throw "Sensor update failed ($failure). Could not restore $($before.Inf): $_" }
            }
        }
        if ($script:needsReboot) { Write-Warning 'Reboot and verify the binding with -Action Status.' }
        throw $failure
    }
    if ($script:needsReboot) {
        Write-Warning "Reboot, then run -Action Status to verify $target on $($before.Id)."
        exit 3010
    }
    if ($Action -eq 'Revert' -and $saved) { Remove-Item -LiteralPath $binding }
} finally { Stop-Transcript | Out-Null }
