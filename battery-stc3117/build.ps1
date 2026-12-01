# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TypixNode
# Build the STC3117 battery driver package (ARM64) with MSVC + WDK, no VS project.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\build.ps1 -Output C:\build\battery-stc3117
#
# Produces -Output\stc3117batt\ : stc3117batt.sys + stc3117batt.inf + stc3117batt.cat (+ .pdb)
# -Output is mandatory: under Windows PowerShell 5.1 $PSScriptRoot is empty
# inside param() defaults.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Output,
    [string]$Source = '',
    [string]$WdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10",
    [string]$SdkVersion = '10.0.26100.0',
    [string]$WdkVersion = '10.0.26100.0',
    [string]$KmdfVersion = '1.15',
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [switch]$Analyze,
    [switch]$KeepWork,
    [string]$CertificateThumbprint = ''
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (!$Source) { $Source = $PSScriptRoot }
$Source = [IO.Path]::GetFullPath($Source)
$Output = [IO.Path]::GetFullPath($Output)

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path $vswhere)) { throw 'Visual Studio with ARM64 C++ tools is required.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath
if (!$vs) { throw 'Visual Studio ARM64 C++ tools were not found.' }
$init = 'call "' + $vs + '\VC\Auxiliary\Build\vcvarsall.bat" amd64_arm64 ' + $SdkVersion + ' >nul'

$km = Join-Path $WdkRoot "Include\$WdkVersion\km"
$shared = Join-Path $WdkRoot "Include\$WdkVersion\shared"
$kmLib = Join-Path $WdkRoot "Lib\$WdkVersion\km\arm64"
$kmdfInc = Join-Path $WdkRoot "Include\wdf\kmdf\$KmdfVersion"
$kmdfLib = Join-Path $WdkRoot "Lib\wdf\kmdf\arm64\$KmdfVersion"
$inf2cat = Join-Path $WdkRoot "bin\$WdkVersion\x86\Inf2Cat.exe"
$sign = Join-Path $WdkRoot "bin\$SdkVersion\x64\signtool.exe"

function Require-File([string]$Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing build prerequisite: $Path" }
}
foreach ($f in @("$km\ntddk.h", "$shared\batclass.h", "$km\wmilib.h", "$kmdfInc\wdf.h",
                 "$kmLib\ntoskrnl.lib", "$kmLib\hal.lib", "$kmLib\battc.lib", "$kmLib\wmilib.lib", "$kmLib\ntstrsafe.lib", "$kmLib\BufferOverflowFastFailK.lib",
                 "$kmdfLib\WdfDriverEntry.lib", "$kmdfLib\WdfLdr.lib", $inf2cat)) { Require-File $f }
if ($CertificateThumbprint) {
    if ($CertificateThumbprint -notmatch '^[0-9A-Fa-f]{40}$') { throw 'CertificateThumbprint must be a SHA-1 thumbprint.' }
    Require-File $sign
}

function Invoke-Vc([string]$Command, [string]$What) {
    & cmd.exe /d /s /c ($init + ' && ' + $Command)
    if ($LASTEXITCODE) { throw "$What failed (exit $LASTEXITCODE)" }
}

function Set-PackageIdentity([string]$Directory) {
    # Windows deduplicates driver packages by INF content; stamp the binary hash
    # into the INF so every rebuild is a distinct package.
    $identity = @("; Build configuration: $Configuration")
    foreach ($file in Get-ChildItem $Directory -File | Where-Object Extension -in '.sys' | Sort-Object Name) {
        $identity += "; $($file.Name) SHA256: $((Get-FileHash $file.FullName -Algorithm SHA256).Hash)"
    }
    foreach ($inf in Get-ChildItem $Directory -Filter *.inf) {
        $contents = [IO.File]::ReadAllText($inf.FullName).TrimEnd() + "`r`n" + ($identity -join "`r`n") + "`r`n"
        [IO.File]::WriteAllText($inf.FullName, $contents, [Text.Encoding]::Unicode)
    }
}

function Get-PeMachine([string]$Path) {
    $b = [IO.File]::ReadAllBytes($Path)
    $pe = [BitConverter]::ToInt32($b, 0x3C)
    return ('0x{0:X4}' -f [BitConverter]::ToUInt16($b, $pe + 4))
}

$kv = $KmdfVersion.Split('.')
$work = Join-Path $Output ('.work\' + [Guid]::NewGuid().ToString('N'))
New-Item $work -ItemType Directory -Force | Out-Null
Copy-Item (Join-Path $Source 'src\*') $work

$opt = if ($Configuration -eq 'Debug') { '/Od /DDBG=1' } else { '/O2 /DDBG=0' }
$cc = 'cl /nologo /TC /W4 /WX /kernel /Zi /Gy /GS /guard:cf- /external:anglebrackets /external:W0 ' + $opt +
    ' /D_ARM64_ /DARM64 /DWINNT=1 /D_ARM64_WINAPI_PARTITION_DESKTOP_SDK_AVAILABLE=1' +
    ' /DNTDDI_VERSION=0x0A000008 /D_WIN32_WINNT=0x0A00 /DNTSTRSAFE_LIB' +
    " /DKMDF_VERSION_MAJOR=$($kv[0]) /DKMDF_VERSION_MINOR=$($kv[1])" +
    ' /I"' + $km + '" /I"' + $shared + '" /I"' + $kmdfInc + '" /I"' + $work + '"'
if ($Analyze) { $cc = $cc.Replace(' /WX', '') + ' /analyze /analyze:external-' }
$link = 'link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:FxDriverEntry /MACHINE:ARM64 /DEBUG /INCREMENTAL:NO' +
    ' /OPT:REF /OPT:ICF /LIBPATH:"' + $kmdfLib + '" /LIBPATH:"' + $kmLib + '"'
$rc = 'rc /nologo /i"' + $km + '" /i"' + $shared + '"'
$sources = 'driver.c battery.c gauge.c rp1i2c.c'

Push-Location $work
try {
    Invoke-Vc ($cc + ' /Fdstc3117batt.pdb /c ' + $sources) 'compile'
    Invoke-Vc ($rc + ' /fo stc3117batt.res stc3117batt.rc') 'resources'
    Invoke-Vc ($link + ' /OUT:stc3117batt.sys /PDB:stc3117batt.pdb ' + $sources.Replace('.c', '.obj') +
               ' stc3117batt.res WdfDriverEntry.lib WdfLdr.lib battc.lib wmilib.lib ntstrsafe.lib ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib') 'link'
} finally {
    Pop-Location
}

$stage = Join-Path $work 'pkg'
New-Item $stage -ItemType Directory -Force | Out-Null
Copy-Item (Join-Path $Source 'inf\stc3117batt.inf') $stage
Copy-Item (Join-Path $work 'stc3117batt.sys') $stage
if ($CertificateThumbprint) {
    & $sign sign /fd SHA256 /s My /sha1 $CertificateThumbprint (Join-Path $stage 'stc3117batt.sys')
    if ($LASTEXITCODE) { throw 'stc3117batt.sys signing failed' }
}
Set-PackageIdentity $stage
& $inf2cat "/driver:$stage" /os:10_GE_ARM64
if ($LASTEXITCODE) { throw 'catalog generation failed' }
if ($CertificateThumbprint) {
    & $sign sign /fd SHA256 /s My /sha1 $CertificateThumbprint (Join-Path $stage 'stc3117batt.cat')
    if ($LASTEXITCODE) { throw 'catalog signing failed' }
}
$dest = Join-Path $Output 'stc3117batt'
if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
New-Item $dest -ItemType Directory -Force | Out-Null
Copy-Item "$stage\*" $dest -Recurse -Force
Copy-Item (Join-Path $work 'stc3117batt.pdb') $dest -Force

Write-Host ''
Write-Host "Package in $dest"
foreach ($f in Get-ChildItem $dest -File) {
    $machine = if ($f.Extension -eq '.sys') { ' machine=' + (Get-PeMachine $f.FullName) } else { '' }
    Write-Host ('  {0,-24} {1,10:N0} bytes{2}' -f $f.Name, $f.Length, $machine)
}
if (!$KeepWork) { Remove-Item (Join-Path $Output '.work') -Recurse -Force -ErrorAction SilentlyContinue }
