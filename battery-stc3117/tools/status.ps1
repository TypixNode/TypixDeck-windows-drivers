# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TypixNode
# Short status of the STC3117 battery driver (small console output):
# device state, the driver's Diag* values, what Windows reports
# (GetSystemPowerStatus, Win32_Battery) and the critical battery action.
#   powershell -NoProfile -ExecutionPolicy Bypass -File status.ps1 [-Pins] [-Watch <seconds>]
param([switch]$Pins, [int]$Watch = 0)
$HwId = 'Root\TypixDeckStc3117'
$Key = 'HKLM:\SYSTEM\CurrentControlSet\Services\Stc3117Batt\Parameters'
Add-Type -Namespace Stc3117 -Name Pwr -ErrorAction SilentlyContinue -MemberDefinition @'
[StructLayout(LayoutKind.Sequential)]
public struct SYSTEM_POWER_STATUS { public byte ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; public int BatteryLifeTime, BatteryFullLifeTime; }
[DllImport("kernel32.dll")] public static extern bool GetSystemPowerStatus(out SYSTEM_POWER_STATUS s);
'@

function Show {
    Get-PnpDevice -Class Battery -ErrorAction SilentlyContinue | ForEach-Object {
        $ids = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data
        $mark = if ($ids -contains $HwId) { '*' } else { ' ' }
        "{0} {1} {2} {3}" -f $mark, $_.Status, $_.InstanceId, $_.FriendlyName
    }
    $p = Get-ItemProperty $Key -ErrorAction SilentlyContinue
    if ($p) {
        $signed = 'DiagCurrentMa', 'DiagRateMw', 'DiagTemperatureC'
        $names = $p.PSObject.Properties.Name | Where-Object { $_ -like 'Diag*' -or $_ -eq 'StartGuard' } | Sort-Object
        if (!$Pins) { $names = $names | Where-Object { $_ -notmatch '^Diag(Boot|Claimed|Err)(Ctrl|Status|Pad|Rio)' } }
        foreach ($n in $names) {
            $v = $p.$n
            if ($v -is [int] -or $v -is [long]) {
                if ($signed -contains $n) { '{0}={1}' -f $n, [int]$v }
                elseif ($n -match 'Ctrl|Status$|Pad|Rio|Mode|Error|ChipId|SeedByte') { '{0}=0x{1:X}' -f $n, $v }
                else { '{0}={1}' -f $n, [uint32]$v }
            } else { "$n=$v" }
        }
        'SocSource: 0 none/unknown, 1 gauge (seeded), 2 voltage estimate, 3 stale (gauge not answering)'
    } else { 'driver Parameters key not found (not installed?)' }

    $s = New-Object Stc3117.Pwr+SYSTEM_POWER_STATUS
    if ([Stc3117.Pwr]::GetSystemPowerStatus([ref]$s)) {
        $ac = @{ 0 = 'offline'; 1 = 'online'; 255 = 'unknown' }[[int]$s.ACLineStatus]
        'GetSystemPowerStatus: AC={0} percent={1} flag=0x{2:X2} lifetime_s={3}' -f $ac, $s.BatteryLifePercent, $s.BatteryFlag, $s.BatteryLifeTime
    }
    Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue | ForEach-Object {
        'Win32_Battery: {0} charge={1}% status={2} est_runtime_min={3}' -f $_.Name, $_.EstimatedChargeRemaining, $_.BatteryStatus, $_.EstimatedRunTime
    }
    $q = powercfg /q SCHEME_CURRENT SUB_BATTERY BATACTIONCRIT | Out-String
    $m = [regex]::Matches($q, '0x([0-9a-fA-F]{8})')
    if ($m.Count -ge 2) {
        $names = @('do nothing', 'sleep', 'hibernate', 'shut down')
        $a = [Convert]::ToInt32($m[$m.Count - 2].Groups[1].Value, 16); $d = [Convert]::ToInt32($m[$m.Count - 1].Groups[1].Value, 16)
        'critical battery action (current scheme): AC={0} DC={1}' -f $names[$a], $names[$d]
    }
}

if ($Watch -gt 0) { while ($true) { Clear-Host; Get-Date -Format s; Show; Start-Sleep $Watch } } else { Show }
