# TypixDeck-windows-drivers

[繁體中文](README.zh-TW.md)

Windows 11 ARM64 drivers that are specific to the **TypixDeck** handheld: a
Raspberry Pi Compute Module 5 carrier with a 3.2" 1024x768 RGB DPI panel and a
Goodix GT911 capacitive touch controller.

> **Unofficial and experimental.** This is not official Raspberry Pi,
> Microsoft or Goodix software and is not affiliated with or endorsed by them.
> Everything here is **test-signed kernel code** that needs test signing on
> and Secure Boot off. Use it on a device you can afford to reinstall.

## Hardware

| | |
|---|---|
| Compute module | Raspberry Pi CM5 (tested: CM5 Lite, BCM2712 D0) |
| Display | 3.2" 1024x768 RGB DPI panel on RP1 GPIO (DPI) |
| Touch | Goodix GT911 on RP1 GPIO10 (SDA) / GPIO11 (SCL), INT on GPIO27; reset controlled by the on-board ESP32-S3 co-processor |
| Battery | ST STC3117 fuel gauge (0x70) on RP1 GPIO38 (SDA) / GPIO39 (SCL) = module SDA0/SCL0, behind a CM5/ESP32 I2C mux |
| Firmware | [rpi5-uefi](https://github.com/damian5466/rpi5-uefi) (ACPI mode) with its RP1 GPIO / I2C drivers |

## Status

| Function | Directory | Status | Licence |
|---|---|---|---|
| Touch: GT911 as a HID touch screen (VHF) | [`touch-gt911`](touch-gt911/README.md) | **works** in the root-enumerated polling mode: Windows shows a 5-point "HID-compliant touch screen", and the desktop was operated by finger (tap, sign-in, normal use) on the real device. **Untested**: 2-5 simultaneous contacts, the ACPI/SPB mode, interrupt-driven reporting, sleep/resume | MIT |
| Touch: ACPI node for the SPB/interrupt mode | [`uefi`](uefi/README.md) | optional firmware patch, **untested** on hardware | BSD-2-Clause-Patent |
| Battery: STC3117 fuel gauge as a Windows system battery | [`battery-stc3117`](battery-stc3117/README.md) | **works** on the device while charging: gauge SOC, charging/AC state, Windows battery APIs agree, 16 min without I2C errors. **Untested**: taskbar icon (not looked at), unplugged/discharging path, sleep/resume | MIT |
| Display: built-in DPI panel | - | the panel is lit in Windows by an RP1 DPI UEFI GOP patch (firmware framebuffer, no Windows display driver); that patch is **not published here yet** | - |

Details, settings and diagnostics are in the driver's README.

## Relation to rpi-windows-arm64-drivers

[rpi-windows-arm64-drivers](https://github.com/TypixNode/rpi-windows-arm64-drivers)
is the generic collection for Raspberry Pi boards (Wi-Fi CYW43455, the CM5 Wi-Fi
firmware patch, USB, and so on). A TypixDeck needs those too. This repository
holds only what is specific to the TypixDeck carrier (pin assignment, panel,
touch controller). The touch driver was first developed in that collection
and moved here.

## Quick start

1. Boot Windows 11 ARM64 on the TypixDeck with rpi5-uefi; turn test signing on
   ([docs/INSTALL.md](docs/INSTALL.md)).
2. Build on a Windows machine with VS 2022 (ARM64 tools) and WDK 10.0.26100
   ([docs/BUILD.md](docs/BUILD.md)):

   ```bat
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
   ```

3. On the device, elevated:

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\install.ps1 -Dir C:\build\touch-gt911\gt911touch
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\status.ps1
   ```

## Layout

| Path | Contents |
|---|---|
| [`touch-gt911/`](touch-gt911/README.md) | GT911 touch driver: `src/`, `inf/`, `build.ps1`, `tools/install.ps1`, `tools/status.ps1` |
| [`battery-stc3117/`](battery-stc3117/README.md) | STC3117 battery driver (battery class miniport): `src/`, `inf/`, `build.ps1`, `tools/install.ps1`, `tools/uninstall.ps1`, `tools/status.ps1` |
| [`uefi/`](uefi/README.md) | optional edk2-platforms ACPI patch for the touch controller |
| [`tools/`](tools/new_test_cert.ps1) | `new_test_cert.ps1`: test-signing certificate |
| [`docs/`](docs/BUILD.md) | [BUILD.md](docs/BUILD.md), [INSTALL.md](docs/INSTALL.md) |

## Licence

MIT ([LICENSE](LICENSE)), except [`uefi/`](uefi/LICENSE), which is
BSD-2-Clause-Patent like the EDK2 code it patches.
