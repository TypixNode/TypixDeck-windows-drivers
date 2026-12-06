# Installing on a TypixDeck

[繁體中文](#繁體中文)

Everything here is **test-signed only**. Commands run elevated on the device,
from the root of a checkout (or copy) of this repository.

## 1. Firmware

Boot Windows 11 ARM64 with [rpi5-uefi](https://github.com/damian5466/rpi5-uefi)
and its RP1 drivers. The touch driver needs no firmware change in its default
(root-enumerated) mode; the optional ACPI patch is described in
[`uefi/README.md`](../uefi/README.md). On TypixDeck the built-in panel is lit in
Windows by an RP1 DPI UEFI GOP patch that is not published yet.

## 2. Prepare Windows

```bat
powercfg /h off
bcdedit /set testsigning on
```

Secure Boot must be off. Reboot; the desktop shows a "Test Mode" watermark.

## 3. Test certificate (once per device)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
```

[`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1) creates a self-signed
code-signing certificate `CN=TypixDeck Test Driver Signing` in
`LocalMachine\My` and trusts it in `Root` and `TrustedPublisher`. The install
script also accepts the test certificates created by
[rpi-windows-arm64-drivers](https://github.com/TypixNode/rpi-windows-arm64-drivers),
so a device set up for that collection needs no second certificate.

## 4. Touch driver

Copy the build output (`<Output>\gt911touch\`, see [BUILD.md](BUILD.md)) to the
device, then:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\install.ps1 -Dir C:\build\touch-gt911\gt911touch
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\status.ps1
```

`install.ps1` signs the `.sys` and a fresh catalog with the test certificate,
creates the root device `Root\TypixDeckGt911` if needed and runs
`pnputil /add-driver /install`; no reboot. Its log is
`C:\ProgramData\Gt911Touch\install.log`. Settings, diagnostics and orientation
checks: [`touch-gt911/README.md`](../touch-gt911/README.md).

## 5. Remove

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\install.ps1 -Uninstall
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1 -Remove
bcdedit /set testsigning off
```

The test certificate's private key lets anyone holding it sign kernel code the
machine loads while test signing is on; remove it when you are done.

## 繁體中文

1. 用 [rpi5-uefi](https://github.com/damian5466/rpi5-uefi) 開 Windows 11 ARM64；觸控預設模式不用改韌體。
2. `powercfg /h off`、`bcdedit /set testsigning on`，關 Secure Boot 後重開機。
3. 每台裝置一次：`tools\new_test_cert.ps1`（建立並信任 `CN=TypixDeck Test Driver Signing`）。
4. 把編譯輸出複製到裝置，執行 `touch-gt911\tools\install.ps1 -Dir <gt911touch 目錄>`，再用
   `touch-gt911\tools\status.ps1` 看狀態；不用重開機，記錄在 `C:\ProgramData\Gt911Touch\install.log`。
5. 移除：`install.ps1 -Uninstall`、`tools\new_test_cert.ps1 -Remove`、`bcdedit /set testsigning off`。
