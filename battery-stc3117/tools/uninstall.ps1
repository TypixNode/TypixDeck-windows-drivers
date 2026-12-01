# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TypixNode
# Remove the STC3117 battery driver (run elevated).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File uninstall.ps1 [-KeepPowerPolicy] [-ClearSettings]
#
# Removes the Root\TypixDeckStc3117 device and every installed copy of
# stc3117batt.inf, then restores the critical battery action saved by
# install.ps1 (-LogDir\powerpolicy-backup.json; skipped with -KeepPowerPolicy).
# -ClearSettings also deletes the service's Parameters key (tuning, StartGuard,
# Diag* values). Nothing is ever written to the fuel gauge, so there is
# nothing to undo on the hardware.
[CmdletBinding()]
param(
    [string]$LogDir = "$env:ProgramData\Stc3117Batt",
    [switch]$KeepPowerPolicy,
    [switch]$ClearSettings
)
$ErrorActionPreference = 'Stop'
$HwId = 'Root\TypixDeckStc3117'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'install.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8 }

$devs = Get-PnpDevice -Class Battery -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like 'ROOT\*' -and
    ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data -contains $HwId)
}
foreach ($d in $devs) {
    L "remove device $($d.InstanceId)"
    pnputil /remove-device $d.InstanceId | Out-String | ForEach-Object { L $_ }
    "removed $($d.InstanceId)"
}
$pkgs = pnputil /enum-drivers | Out-String
foreach ($m in [regex]::Matches($pkgs, '(oem\d+\.inf)\s+\S[^\r\n]*\s+(stc3117batt\.inf)')) {
    L "delete $($m.Groups[1].Value)"
    pnputil /delete-driver $m.Groups[1].Value /uninstall /force | Out-String | ForEach-Object { L $_ }
    "deleted driver package $($m.Groups[1].Value)"
}

if (!$KeepPowerPolicy) {
    $backup = Join-Path $LogDir 'powerpolicy-backup.json'
    if (Test-Path $backup) {
        foreach ($e in @(Get-Content $backup -Raw | ConvertFrom-Json)) {
            powercfg /setacvalueindex $e.Scheme SUB_BATTERY BATACTIONCRIT $e.Ac | Out-Null
            powercfg /setdcvalueindex $e.Scheme SUB_BATTERY BATACTIONCRIT $e.Dc | Out-Null
            L "scheme $($e.Scheme): critical action restored AC $($e.Ac) DC $($e.Dc)"
        }
        powercfg /setactive SCHEME_CURRENT | Out-Null
        Remove-Item $backup
        'critical battery action restored'
    } else {
        'no power policy backup found; critical battery action left as is'
    }
}

if ($ClearSettings) {
    Remove-Item 'HKLM:\SYSTEM\CurrentControlSet\Services\Stc3117Batt\Parameters' -Recurse -ErrorAction SilentlyContinue
    L 'Parameters key removed'
}
'uninstalled (details in ' + $log + ')'
