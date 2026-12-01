# SPDX-License-Identifier: MIT
# Install / remove the GT911 touch driver on the target board (run elevated).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Dir <dir containing gt911touch.inf>
#   powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 -Uninstall
#
# Install: re-signs gt911touch.sys and a fresh catalog with the local test
# certificate (tools\new_test_cert.ps1 at the repository root), creates the
# root-enumerated device Root\TypixDeckGt911 if it does not exist yet, then
# pnputil /add-driver /install. No reboot is needed.
# Test signing must be on. Output goes to -LogDir\install.log; the console
# gets only a few lines (the target may be reachable only over a slow link).
[CmdletBinding()]
param(
    [string]$Dir = '',
    [string[]]$CertSubject = @('CN=TypixDeck Test Driver Signing', 'CN=CM5 Test Driver Signing', 'CN=CYW43455 Test Driver Signing'),
    [string]$LogDir = "$env:ProgramData\Gt911Touch",
    [switch]$Uninstall
)
$ErrorActionPreference = 'Stop'
$HwId = 'Root\TypixDeckGt911'
New-Item $LogDir -ItemType Directory -Force | Out-Null
$log = Join-Path $LogDir 'install.log'
function L([string]$m) { "$(Get-Date -Format s) $m" | Out-File $log -Append -Encoding utf8 }

function Get-OurDevices {
    Get-PnpDevice -Class HIDClass -ErrorAction SilentlyContinue | Where-Object {
        $_.InstanceId -like 'ROOT\HIDCLASS\*' -and
        ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data -contains $HwId)
    }
}

if ($Uninstall) {
    foreach ($d in Get-OurDevices) { L "remove device $($d.InstanceId)"; pnputil /remove-device $d.InstanceId | Out-String | ForEach-Object { L $_ } }
    $pkgs = pnputil /enum-drivers | Out-String
    foreach ($m in [regex]::Matches($pkgs, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+(\S+)')) {
        if ($m.Groups[2].Value -eq 'gt911touch.inf') {
            L "delete $($m.Groups[1].Value)"
            pnputil /delete-driver $m.Groups[1].Value /uninstall /force | Out-String | ForEach-Object { L $_ }
        }
    }
    'uninstalled (details in ' + $log + ')'
    exit 0
}

if (!$Dir) { throw 'Specify -Dir <package directory>.' }
$Dir = (Resolve-Path $Dir).Path
$inf = Join-Path $Dir 'gt911touch.inf'
if (!(Test-Path $inf)) { throw "Missing $inf" }
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') { throw 'Test signing is off.' }
$cert = $null
foreach ($s in $CertSubject) { if (!$cert) { $cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object Subject -eq $s | Select-Object -First 1 } }
if (!$cert) { throw 'No test certificate in LocalMachine\My: run tools\new_test_cert.ps1 (repository root) first.' }
L "package $Dir, certificate $($cert.Subject) $($cert.Thumbprint)"

$r = Set-AuthenticodeSignature (Join-Path $Dir 'gt911touch.sys') -Certificate $cert -HashAlgorithm SHA256
L "sign sys: $($r.Status)"
Remove-Item (Join-Path $Dir 'gt911touch.cat') -ErrorAction SilentlyContinue
Remove-Item (Join-Path $Dir '*.pdb') -ErrorAction SilentlyContinue
$tmp = Join-Path $env:TEMP 'gt911touch.cat'
New-FileCatalog -Path $Dir -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null
Move-Item $tmp (Join-Path $Dir 'gt911touch.cat') -Force
$r = Set-AuthenticodeSignature (Join-Path $Dir 'gt911touch.cat') -Certificate $cert -HashAlgorithm SHA256
L "sign cat: $($r.Status)"

if (!(Get-OurDevices)) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Gt911RootDevice {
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
    $rc = [Gt911RootDevice]::Create($HwId, 'HIDClass', [Guid]'745a17a0-74d3-11d0-b6fe-00a0c90f57da')
    L "create root device: $rc"
    if ($rc) { throw "creating $HwId failed: Win32 error $rc" }
}

L "pnputil /add-driver $inf /install"
pnputil /add-driver $inf /install | Out-String | ForEach-Object { L $_ }
Start-Sleep 5
foreach ($d in Get-OurDevices) {
    $p = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
    $s = "$($d.InstanceId) $($d.Status) problem=$p"
    L $s
    $s
}
