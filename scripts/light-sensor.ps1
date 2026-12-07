# Only needed if Apple's Boot Camp display drivers are installed: they claim the light sensor,
# and Windows' automatic brightness cannot see it until it is switched back.
#
# Switches the Studio Display's ambient light sensor (MI_08) between Apple's Boot Camp
# null driver (raw HID for apps) and Windows' own HID sensor class driver (Sensor API,
# which Windows' adaptive brightness reads). Run elevated.
#
#   -Action Switch      Windows' sensor driver onto the light sensor
#   -Action Revert      Apple's null driver back onto it
#   -Action RestartDes  restart the Display Enhancement Service (it reads capabilities at start)
#   -Action Status      report only
#
# Touches one device (HID\VID_05AC&PID_1114&MI_08). Nothing is removed from the driver store.
param(
    [Parameter(Mandatory)][ValidateSet('Switch', 'Revert', 'RestartDes', 'Status')] [string]$Action
)

$ErrorActionPreference = 'Continue'
$here = Join-Path $env:LOCALAPPDATA 'StudioDisplayBrightness'
New-Item -ItemType Directory -Force -Path $here | Out-Null
$log = Join-Path $here ("log-{0}-{1}.txt" -f $Action.ToLower(), (Get-Date -Format 'HHmmss'))
Start-Transcript -Path $log -Force | Out-Null

$AlsHwId    = 'HID\VID_05AC&PID_1114&MI_08'
$GenericId  = 'HID_DEVICE_UP:0020_U:0041'
$WindowsInf = Join-Path $env:windir 'INF\sensorshidclassdriver.inf'
# Apple's Boot Camp file (AppleDisplayNull64.inf) gets a different oemNN.inf name on every PC.
$AppleInf   = $null
$published  = $null
foreach ($line in (pnputil /enum-drivers)) {
    if ($line -match '^Published Name:\s*(\S+)') { $published = $Matches[1] }
    elseif ($line -match '^Original Name:\s*appledisplaynull64\.inf' -and $published) { $AppleInf = Join-Path $env:windir "INF\$published" }
}

function Show-State {
    $dev = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'HID\VID_05AC&PID_1114&MI_08*' }
    foreach ($d in $dev) {
        $p = Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverInfPath, DEVPKEY_Device_Service, DEVPKEY_Device_DriverInfSection -ErrorAction SilentlyContinue
        "device   : $($d.InstanceId)"
        "  status : $($d.Status)  problem: $($d.Problem)  class: $($d.Class)  name: $($d.FriendlyName)"
        "  inf    : $($p[0].Data)  section: $($p[2].Data)  service: $($p[1].Data)"
    }
    "sensor-class devices:"
    Get-PnpDevice -PresentOnly -Class Sensor -ErrorAction SilentlyContinue | ForEach-Object { "  $($_.Status)  $($_.FriendlyName)  $($_.InstanceId)" }
    "services :"
    Get-Service DisplayEnhancementService, SensorService, SensrSvc -ErrorAction SilentlyContinue | ForEach-Object { "  $($_.Name) $($_.Status)" }
}

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
"action: $Action   elevated: $admin   $(Get-Date -Format o)"
"--- before"
Show-State

if ($Action -ne 'Status' -and -not $admin) {
    "NOT ELEVATED - nothing changed."
    Stop-Transcript | Out-Null
    exit 2
}

Add-Type -Namespace Sbpp -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevicesW(
    IntPtr hwndParent, string HardwareId, string FullInfPath, uint InstallFlags, out bool bRebootRequired);
'@

function Install-Forced([string]$HardwareId, [string]$InfPath) {
    $reboot = $false
    # INSTALLFLAG_FORCE (1): install this INF's driver even if the current one ranks better.
    $ok = [Sbpp.NewDev]::UpdateDriverForPlugAndPlayDevicesW([IntPtr]::Zero, $HardwareId, $InfPath, 1, [ref]$reboot)
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    "UpdateDriverForPlugAndPlayDevices('$HardwareId', '$InfPath') -> ok=$ok lastError=0x$('{0:X8}' -f $err) rebootRequired=$reboot"
    return $ok
}

switch ($Action) {
    'Switch' {
        "--- switching the light sensor to Windows' sensor driver"
        if (-not (Install-Forced $AlsHwId $WindowsInf)) {
            "specific id failed; trying the generic HID sensor id"
            Install-Forced $GenericId $WindowsInf | Out-Null
        }
    }
    'Revert' {
        "--- putting Apple's null driver back on the light sensor"
        if (-not $AppleInf) { "Apple's AppleDisplayNull64.inf is not installed on this PC - nothing to revert to."; break }
        if (-not (Install-Forced $AlsHwId $AppleInf)) {
            "forced install failed; removing the device node and rescanning so Windows picks its best match"
            $d = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'HID\VID_05AC&PID_1114&MI_08*' } | Select-Object -First 1
            if ($d) { pnputil /remove-device "$($d.InstanceId)" }
            pnputil /scan-devices
        }
    }
    'RestartDes' {
        "--- restarting the Display Enhancement Service"
        Restart-Service DisplayEnhancementService -Force
    }
}

Start-Sleep -Seconds 3
"--- after"
Show-State
Stop-Transcript | Out-Null
