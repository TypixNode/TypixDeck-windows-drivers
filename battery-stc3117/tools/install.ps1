# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TypixNode
# Install the STC3117 battery driver on the target board (run elevated).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Dir <dir containing stc3117batt.inf>
#   ... -KeepPowerPolicy   do not touch the critical battery action
#
# Steps:
#  1. Power policy (unless -KeepPowerPolicy): the current "critical battery
#     action" (AC and DC) of every power scheme is saved to
#     -LogDir\powerpolicy-backup.json, then set to 0 = "Do nothing". Windows'
#     default on battery is Hibernate, and with hibernation off (powercfg /h
#     off, as docs\INSTALL.md recommends) the power manager shuts down instead.
#     Until the reported percentage has been checked against the real pack an
#     early or wrong low reading must not power the deck off. uninstall.ps1
#     restores the saved values.
#  2. Signs stc3117batt.sys and a fresh catalog with the local test certificate
#     (tools\new_test_cert.ps1 at the repository root).
#  3. Creates the root-enumerated device Root\TypixDeckStc3117 (Battery class)
#     if it does not exist yet, then pnputil /add-driver /install. No reboot.
# Nothing is scheduled; nothing keeps running besides the driver itself.
# Test signing must be on. Details go to -LogDir\install.log.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Dir,
    [string[]]$CertSubject = @('CN=TypixDeck Test Driver Signing', 'CN=CM5 Test Driver Signing', 'CN=CYW43455 Test Driver Signing'),
    [string]$LogDir = "$env:ProgramData\Stc3117Batt",
    [switch]$KeepPowerPolicy
)
$ErrorActionPreference = 'Stop'
$HwId = 'Root\TypixDeckStc3117'
$BatteryClass = [Guid]'72631e54-78a4-11d0-bcf7-00aa00b7b32a'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'install.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8 }

function Get-OurDevices {
    Get-PnpDevice -Class Battery -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like 'ROOT\*' -and
        ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data -contains $HwId)
    }
}

# Current AC/DC index of SUB_BATTERY\BATACTIONCRIT for a scheme: the last two
# hex values in "powercfg /q" output are the AC and DC indexes (language independent).
function Get-CritAction([string]$Scheme) {
    $out = powercfg /q $Scheme SUB_BATTERY BATACTIONCRIT | Out-String
    $m = [regex]::Matches($out, '0x([0-9a-fA-F]{8})')
    if ($m.Count -lt 2) { return $null }
    return @{ Ac = [Convert]::ToInt32($m[$m.Count - 2].Groups[1].Value, 16); Dc = [Convert]::ToInt32($m[$m.Count - 1].Groups[1].Value, 16) }
}

$Dir = (Resolve-Path $Dir).Path
$inf = Join-Path $Dir 'stc3117batt.inf'
if (!(Test-Path $inf)) { throw "Missing $inf" }
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') { throw 'Test signing is off.' }
$cert = $null
foreach ($s in $CertSubject) { if (!$cert) { $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $s | Select-Object -First 1 } }
if (!$cert) { throw 'No test certificate in LocalMachine\My: run tools\new_test_cert.ps1 (repository root) first.' }
L "package $Dir, certificate $($cert.Subject) $($cert.Thumbprint)"

# 1. power policy
if (!$KeepPowerPolicy) {
    $backup = Join-Path $LogDir 'powerpolicy-backup.json'
    $schemes = [regex]::Matches((powercfg /list | Out-String), '([0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12})') |
        ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique
    $saved = @()
    if (Test-Path $backup) { $saved = @(Get-Content $backup -Raw | ConvertFrom-Json) }   # keep the first backup (true originals)
    foreach ($g in $schemes) {
        $cur = Get-CritAction $g
        if (!$cur) { L "scheme $g : BATACTIONCRIT not readable, skipped"; continue }
        if (!($saved | Where-Object { $_.Scheme -eq $g })) { $saved += [pscustomobject]@{ Scheme = $g; Ac = $cur.Ac; Dc = $cur.Dc } }
        powercfg /setacvalueindex $g SUB_BATTERY BATACTIONCRIT 0 | Out-Null
        powercfg /setdcvalueindex $g SUB_BATTERY BATACTIONCRIT 0 | Out-Null
        L "scheme $g : critical action AC $($cur.Ac) DC $($cur.Dc) -> 0 (do nothing)"
    }
    $saved | ConvertTo-Json | Out-File $backup -Encoding utf8
    powercfg /setactive SCHEME_CURRENT | Out-Null
    'critical battery action set to "Do nothing" (backup: ' + $backup + ')'
}

# 2. sign
$r = Set-AuthenticodeSignature (Join-Path $Dir 'stc3117batt.sys') -Certificate $cert -HashAlgorithm SHA256
L "sign sys: $($r.Status)"
Remove-Item (Join-Path $Dir 'stc3117batt.cat') -ErrorAction SilentlyContinue
Remove-Item (Join-Path $Dir '*.pdb') -ErrorAction SilentlyContinue
$tmp = Join-Path $env:TEMP 'stc3117batt.cat'
New-FileCatalog -Path $Dir -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null
Move-Item $tmp (Join-Path $Dir 'stc3117batt.cat') -Force
$r = Set-AuthenticodeSignature (Join-Path $Dir 'stc3117batt.cat') -Certificate $cert -HashAlgorithm SHA256
L "sign cat: $($r.Status)"

# 3. device + driver
if (!(Get-OurDevices)) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Stc3117RootDevice {
    [StructLayout(LayoutKind.Sequential)]
    public struct SP_DEVINFO_DATA { public int cbSize; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid g, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiCreateDeviceInfoW(IntPtr set, string name, ref Guid g, string desc, IntPtr hwnd, int flags, ref SP_DEVINFO_DATA d);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref SP_DEVINFO_DATA d, int prop, byte[] buf, int size);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiCallClassInstaller(int dif, IntPtr set, ref SP_DEVINFO_DATA d);
    [DllImport("setupapi.dll")]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    public static int Create(string hwid, string cls, Guid g) {
        IntPtr set = SetupDiCreateDeviceInfoList(ref g, IntPtr.Zero);
        if (set == new IntPtr(-1)) return Marshal.GetLastWin32Error();
        try {
            SP_DEVINFO_DATA d = new SP_DEVINFO_DATA();
            d.cbSize = Marshal.SizeOf(d);
            if (!SetupDiCreateDeviceInfoW(set, cls, ref g, null, IntPtr.Zero, 1, ref d)) return Marshal.GetLastWin32Error();
            byte[] b = System.Text.Encoding.Unicode.GetBytes(hwid + "\0\0");
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, 1, b, b.Length)) return Marshal.GetLastWin32Error();
            if (!SetupDiCallClassInstaller(0x19, set, ref d)) return Marshal.GetLastWin32Error();
            return 0;
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
    $rc = [Stc3117RootDevice]::Create($HwId, 'Battery', $BatteryClass)
    L "create root device: $rc"
    if ($rc) { throw "creating $HwId failed: Win32 error $rc" }
}

L "pnputil /add-driver $inf /install"
pnputil /add-driver $inf /install | Out-String | ForEach-Object { L $_ }
Start-Sleep 8
foreach ($d in Get-OurDevices) {
    $p = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
    $s = "$($d.InstanceId) $($d.Status) problem=$p"
    L $s
    $s
}
'details: ' + $log
