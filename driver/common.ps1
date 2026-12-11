# Machine state survives a reboot, a fresh zip and a different elevated account.
$stateKey = 'HKLM:\SOFTWARE\StudioDisplayBrightness'
$certSubject = 'CN=SbppMonFilter Test Signing'
$stores = 'Root', 'TrustedPublisher'
$monitorClass = [Guid]'4d36e96e-e325-11ce-bfc1-08002be10318'
$serviceKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\SbppMonFilter'

function Read-SbppState {
  if (Test-Path -LiteralPath $stateKey) {
    $json = Get-ItemPropertyValue -LiteralPath $stateKey -Name DriverState
    $state = $json | ConvertFrom-Json
    if ($state.Version -ne 1 -or $state.Active -isnot [bool] -or $null -eq $state.Certs -or $null -eq $state.Monitors) {
      throw 'Invalid driver state. Check HKLM\SOFTWARE\StudioDisplayBrightness.'
    }
    foreach ($c in $state.Certs) {
      if ($c.Thumbprint -notmatch '^[0-9a-f]{40}$' -or $null -eq $c.Added) { throw 'Invalid certificate record.' }
    }
    return $state
  }
}

function Save-SbppState($state) {
  if (-not (Test-Path $stateKey)) { New-Item $stateKey | Out-Null }
  Set-ItemProperty -LiteralPath $stateKey -Name DriverState -Value ($state | ConvertTo-Json -Depth 8 -Compress)
}

function Get-SbppPackages {
  $drivers = @(Get-WindowsDriver -Online -ErrorAction Stop)
  foreach ($p in $drivers) {
    if (-not $p.OriginalFileName) { throw "Missing original INF for $($p.Driver)" }
    if ([IO.Path]::GetFileName($p.OriginalFileName) -eq 'SbppMonFilter.inf') {
      if ($p.Driver -notmatch '^oem\d+\.inf$') { throw "Unexpected published name $($p.Driver)" }
      $p
    }
  }
}

function Invoke-Pnp([string[]]$Arguments) {
  $PSNativeCommandUseErrorActionPreference = $false
  & pnputil.exe @Arguments | Out-Host
  $rc = $LASTEXITCODE
  if ($rc -eq 3010) { return $true }
  if ($rc -ne 0) { throw "pnputil $Arguments failed (exit $rc)" }
  return $false
}

function Get-SbppMonitors {
  # Read the Enum keys too. A phantom monitor can still have a LowerFilters value.
  $enum = 'HKLM:\SYSTEM\CurrentControlSet\Enum'
  $ids = @{}
  $connected = @(Get-PnpDevice -PresentOnly -ErrorAction Stop | Where-Object { $_.InstanceId -like 'DISPLAY\APPAE3A*' })
  foreach ($d in (Get-PnpDevice -ErrorAction Stop)) {
    if ($d.InstanceId -like 'DISPLAY\APPAE3A*') { $ids[$d.InstanceId] = $d }
  }
  $models = if (Test-Path -LiteralPath "$enum\DISPLAY") { Get-ChildItem -LiteralPath "$enum\DISPLAY" }
  foreach ($model in $models) {
    if ($model.PSChildName -notlike 'APPAE3A*') { continue }
    foreach ($node in (Get-ChildItem -LiteralPath $model.PSPath)) {
      $id = "DISPLAY\$($model.PSChildName)\$($node.PSChildName)"
      if (-not $ids.ContainsKey($id)) { $ids[$id] = $null }
    }
  }
  foreach ($d in $connected) { $ids[$d.InstanceId] = $d }
  foreach ($id in $ids.Keys) {
    $key = Get-Item -LiteralPath "$enum\$id"
    $drv = $key.GetValue('Driver')
    $present = $id -in $connected.InstanceId
    $value = $null
    if ($drv) {
      if ($drv -notmatch '^\{4d36e96e-e325-11ce-bfc1-08002be10318\}\\\d+$') { throw "Unexpected monitor key $drv" }
      $sw = Get-Item -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drv"
      $value = $sw.GetValue('BrightnessControl')
      if ($null -ne $value -and $sw.GetValueKind('BrightnessControl') -ne 'DWord') {
        throw "Unexpected BrightnessControl type on $id"
      }
    }
    [pscustomobject]@{
      Id = $id; Present = $present; Status = $ids[$id].Status; Driver = $drv
      Brightness = $value; Lower = $key.GetValue('LowerFilters'); Upper = $key.GetValue('UpperFilters')
    }
  }
}

function Test-SbppStack($m) {
  $stack = (Get-PnpDeviceProperty -InstanceId $m.Id -KeyName DEVPKEY_Device_Stack -ErrorAction Stop).Data
  if (-not $stack) { throw "Cannot verify the stack for $($m.Id)" }
  return [bool]($stack -match '(^|\\)SbppMonFilter$')
}

function Restore-Brightness($m, $value) {
  if ($m.Brightness -eq $value) { return }
  if (-not $m.Driver) { throw "No software key for $($m.Id)" }
  $key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SYSTEM\CurrentControlSet\Control\Class\$($m.Driver)", $true)
  try {
    if ($null -eq $value) { $key.DeleteValue('BrightnessControl', $false) }
    else { $key.SetValue('BrightnessControl', [int]$value, 'DWord') }
    if ($key.GetValue('BrightnessControl') -ne $value) { throw "BrightnessControl restore failed on $($m.Id)" }
  } finally { $key.Close() }
}

function Remove-SbppTrust($records) {
  foreach ($c in $records) {
    foreach ($store in $stores) {
      if ($store -notin $c.Added) { continue }
      $path = "Cert:\LocalMachine\$store\$($c.Thumbprint)"
      if (Test-Path -LiteralPath $path) {
        if ((Get-Item -LiteralPath $path).Subject -ne $certSubject) { throw "Unexpected certificate at $path" }
        Remove-Item -LiteralPath $path
        if (Test-Path -LiteralPath $path) { throw "Still trusted at $path" }
      }
    }
  }
}

function Restart-SbppDes {
  $des = Get-Service DisplayEnhancementService -ErrorAction SilentlyContinue
  if ($des -and $des.Status -eq 'Running') { Restart-Service DisplayEnhancementService }
}

if (-not ('SbppDevReg' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class SbppDevReg {
    [StructLayout(LayoutKind.Sequential)]
    struct SP_DEVINFO_DATA { public uint cbSize; public Guid ClassGuid; public uint DevInst; public IntPtr Reserved; }

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr SetupDiGetClassDevsW(ref Guid classGuid, string enumerator, IntPtr hwnd, uint flags);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiEnumDeviceInfo(IntPtr set, uint index, ref SP_DEVINFO_DATA data);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInstanceIdW(IntPtr set, ref SP_DEVINFO_DATA data, StringBuilder id, int size, out int required);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA data, uint prop, out uint regType, byte[] buf, uint size, out uint required);
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA data, uint prop, byte[] buf, uint size);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);

    const uint ALL_DEVICES = 0;
    const uint SPDRP_UPPERFILTERS = 0x11;
    const uint SPDRP_LOWERFILTERS = 0x12;

    // Removes 'filter' from UpperFilters or LowerFilters; returns what remains, or null if the device was not found.
    public static string[] RemoveFilter(Guid classGuid, string instanceId, string filter, bool upper) {
        uint prop = upper ? SPDRP_UPPERFILTERS : SPDRP_LOWERFILTERS;
        IntPtr set = SetupDiGetClassDevsW(ref classGuid, null, IntPtr.Zero, ALL_DEVICES);
        if (set == new IntPtr(-1)) throw new Win32Exception();
        try {
            for (uint i = 0; ; i++) {
                var d = new SP_DEVINFO_DATA();
                d.cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINFO_DATA));
                if (!SetupDiEnumDeviceInfo(set, i, ref d)) break;
                var sb = new StringBuilder(512);
                int req;
                if (!SetupDiGetDeviceInstanceIdW(set, ref d, sb, sb.Capacity, out req)) continue;
                if (!string.Equals(sb.ToString(), instanceId, StringComparison.OrdinalIgnoreCase)) continue;

                var current = new List<string>();
                uint type, need;
                var buf = new byte[4096];
                if (SetupDiGetDeviceRegistryPropertyW(set, ref d, prop, out type, buf, (uint)buf.Length, out need)) {
                    foreach (var s in Encoding.Unicode.GetString(buf, 0, (int)need).Split('\0'))
                        if (s.Length > 0) current.Add(s);
                }
                else if (Marshal.GetLastWin32Error() != 13) throw new Win32Exception();
                var keep = current.FindAll(s => !string.Equals(s, filter, StringComparison.OrdinalIgnoreCase));
                if (keep.Count == current.Count) return keep.ToArray();
                bool ok;
                if (keep.Count == 0) {
                    ok = SetupDiSetDeviceRegistryPropertyW(set, ref d, prop, null, 0);
                } else {
                    var bytes = Encoding.Unicode.GetBytes(string.Join("\0", keep) + "\0\0");
                    ok = SetupDiSetDeviceRegistryPropertyW(set, ref d, prop, bytes, (uint)bytes.Length);
                }
                if (!ok) throw new Win32Exception();
                return keep.ToArray();
            }
            return null;
        } finally {
            SetupDiDestroyDeviceInfoList(set);
        }
    }
}
'@
}
