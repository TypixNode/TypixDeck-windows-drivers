# SPDX-License-Identifier: MIT
# Short status of the GT911 touch driver (keeps console output small):
# device state, the driver's Diag* registry values, Windows touch metrics and
# the tail of the contact log.
#   powershell -NoProfile -ExecutionPolicy Bypass -File status.ps1 [-Log 10] [-Pins]
param([int]$Log = 8, [switch]$Pins)
$HwId = 'Root\TypixDeckGt911'
Get-PnpDevice -Class HIDClass -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like 'ROOT\HIDCLASS\*' -or $_.FriendlyName -match 'touch screen'
} | ForEach-Object { "{0} {1} {2}" -f $_.Status, $_.InstanceId, $_.FriendlyName }
$p = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\Gt911Touch\Parameters' -ErrorAction SilentlyContinue
if ($p) {
    $names = $p.PSObject.Properties.Name | Where-Object { $_ -like 'Diag*' -or $_ -eq 'StartGuard' } | Sort-Object
    if (!$Pins) { $names = $names | Where-Object { $_ -notmatch '^Diag(Boot|Claimed|NoAck|Err)(Ctrl|Status|Pad|Rio)' } }
    foreach ($n in $names) {
        $v = $p.$n
        if ($v -is [int] -or $v -is [long]) { '{0}=0x{1:X} ({1})' -f $n, $v } else { "$n=$v" }
    }
}
Add-Type -Namespace Gt911 -Name U32 -MemberDefinition '[DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);' -ErrorAction SilentlyContinue
'SM_DIGITIZER=0x{0:X} SM_MAXIMUMTOUCHES={1}' -f [Gt911.U32]::GetSystemMetrics(94), [Gt911.U32]::GetSystemMetrics(95)
# Contact log: LogPath from the registry (NT form \??\C:\...), else the driver default.
$f = if ($p -and $p.PSObject.Properties['LogPath']) { $p.LogPath -replace '^\\\?\?\\', '' } else { "$env:ProgramData\Gt911Touch\contacts.log" }
if ($p -and $p.PSObject.Properties['LogContacts'] -and !$p.LogContacts) { 'contact log off (LogContacts=0)' }
if ($Log -gt 0 -and (Test-Path $f)) { "--- $f ($((Get-Item $f).Length) bytes)"; Get-Content $f -Tail $Log }
