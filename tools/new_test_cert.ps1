# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TypixNode
# Create (once) a self-signed code-signing certificate for test-signing the
# driver packages of this repository, and trust it on this machine.
# (Adapted from tools/new_test_cert.ps1 of rpi-windows-arm64-drivers, MIT.)
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1 -Remove
#
# Usual use: run elevated on the target board; a driver's install script
# (e.g. touch-gt911\tools\install.ps1) then signs with it there (it looks in
# LocalMachine\My for this subject, and also accepts the certificates created by
# rpi-windows-arm64-drivers).
# Alternative: run on the build machine with -KeyStore CurrentUser and pass the
# printed thumbprint to a driver's build.ps1 -CertificateThumbprint (signtool /s My uses
# CurrentUser\My); then import the exported .cer into LocalMachine\Root and
# LocalMachine\TrustedPublisher on the target.
#
# The private key stays in <KeyStore>\My of the machine that ran this script.
# This is a TEST certificate: anyone holding the key can sign kernel code that
# this machine will load while test signing is on. Remove it (-Remove) and run
# "bcdedit /set testsigning off" when you are done.
[CmdletBinding()]
param(
    [string]$Subject = 'CN=TypixDeck Test Driver Signing',
    [string]$CerPath = "$env:ProgramData\TypixDeck\typixdeck_test.cer",
    [ValidateSet('LocalMachine', 'CurrentUser')]
    [string]$KeyStore = 'LocalMachine',
    [switch]$Remove
)
$ErrorActionPreference = 'Stop'

if ($Remove) {
    foreach ($store in "$KeyStore\My", 'LocalMachine\Root', 'LocalMachine\TrustedPublisher') {
        Get-ChildItem "Cert:\$store" | Where-Object Subject -eq $Subject | ForEach-Object {
            "remove $store $($_.Thumbprint)"
            Remove-Item $_.PSPath
        }
    }
    exit 0
}

$cert = Get-ChildItem "Cert:\$KeyStore\My" | Where-Object Subject -eq $Subject | Select-Object -First 1
if (!$cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $Subject `
        -CertStoreLocation "Cert:\$KeyStore\My" -NotAfter (Get-Date).AddYears(5) -KeyUsage DigitalSignature
    "created $($cert.Thumbprint)"
} else {
    "exists  $($cert.Thumbprint)"
}

New-Item (Split-Path $CerPath) -ItemType Directory -Force | Out-Null
Export-Certificate -Cert $cert -FilePath $CerPath | Out-Null
foreach ($store in 'Root', 'TrustedPublisher') {
    if (!(Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Thumbprint -eq $cert.Thumbprint)) {
        Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        "trusted in LocalMachine\$store"
    }
}
"public certificate: $CerPath"
if ((bcdedit /enum '{current}' | Out-String) -notmatch 'testsigning\s+Yes') {
    'NOTE: test signing is off. Enable it with "bcdedit /set testsigning on" and reboot (Secure Boot must be off).'
}
