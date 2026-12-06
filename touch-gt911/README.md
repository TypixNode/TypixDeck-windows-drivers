# touch-gt911: Goodix GT911 touch screen for Windows 11 ARM64

[繁體中文](README.zh-TW.md)

Licence: MIT ([LICENSE](../LICENSE) at the repository root), `SPDX-License-Identifier: MIT` in every file.

A KMDF driver that reads a Goodix GT911 capacitive touch controller and
presents it to Windows as a standard **HID touch screen** (Digitizer page,
usage Touch Screen, 5 contacts) through the Virtual HID Framework (VHF,
`vhf.sys` as lower filter). Windows then shows a "HID-compliant touch screen"
and treats the built-in panel as a touch display; no user-mode component is
involved.

It was written for the **TypixDeck** carrier (Raspberry Pi CM5, 3.2"
1024x768 DPI panel, GT911 on RP1 GPIO10/11, INT on GPIO27), but the HID and
GT911 parts are generic.

## Status

Test system: Compute Module 5 Lite (BCM2712 D0) on the TypixDeck 0720
carrier, Windows 11 ARM64 build 26200, damian5466/rpi5-uefi 21c5034 +
`uefi/edk2-platforms-cm5-wifi-base.patch` from
[rpi-windows-arm64-drivers](https://github.com/TypixNode/rpi-windows-arm64-drivers) +
the (not yet published) RP1 DPI GOP patch, ACPI mode, damian5466
"experimental" RP1 drivers (Pi5Gpio, Pi5I2c), driver 0.1.0.1, test-signed.
That binary had the contact log on by default; 0.1.0.2 changed the log default
(off, new path) and creates the log directory. 0.1.0.3 (this source) makes the
crash guard self-healing (see [Crash guard](#crash-guard-startguard)): 0.1.0.1
and 0.1.0.2 stayed in safe mode for good after one crash of the machine within
30 s of the driver starting, even when another driver caused the crash. 0.1.0.2
and 0.1.0.3 have been built but not yet run on the device.

| Feature | Status |
|---|---|
| Talking to the GT911 over bit-banged I2C on RP1 GPIO10/11 (root-enumerated device) | **works**: ACK at 0x5D, product id `911`, firmware 0x1060, configured resolution 1024x768, Sensor_ID 0, config version 0x47, 5 touch points; 1-byte register read about 0.55 ms |
| Windows sees a touch screen | **works**: `HID-compliant touch screen` started, `GetSystemMetrics(SM_DIGITIZER)` = 0xC1 (integrated touch, multi-input, ready), `SM_MAXIMUMTOUCHES` = 5 |
| Reading contacts from the chip | **works** for one contact (seen in the contact log, 0.1.0.1) |
| Touch actually operates the desktop | **works**: tapping, signing in and using the desktop by finger on the real device (corner coordinates not measured point by point) |
| 2-5 simultaneous contacts | **untested** |
| ACPI node + SPB transport (`ACPI\TPDK0911`, I2C1 controller, GpioInt on GPIO27) | **untested**: compiled only; needs the firmware patch below |
| Interrupt-driven reporting | **missing** in the root-enumerated mode (polling at 10 ms while touched, 20 ms idle); implemented but untested in ACPI mode |
| Sleep / resume | **untested** |
| Device certification (THQA) feature report | **missing**; Windows accepts the digitizer without it |
| Reset / re-configuring the GT911 | **missing** by design: on TypixDeck the reset line belongs to the ESP32 co-processor |

## How it works

Two transports in one binary, chosen from the device's resources:

1. **Root-enumerated (`Root\TypixDeckGt911`), no firmware change, no reboot.**
   The ACPI tables of rpi5-uefi route every RP1 header I2C controller to the
   standard 40-pin header pins: I2C1 is declared with `PinFunction` on
   GPIO2/3, I2C0 on 8/9, I2C2 on 4/5, I2C3 on 6/7 (`Rp1Peripherals.asi`).
   On TypixDeck those pins carry DPI video, and GPIO10/11 (RP1 alt3 = I2C1,
   `pinctrl-rp1.c`) are not reachable through any ACPI-declared controller.
   So this mode maps the RP1 GPIO blocks (BAR1 + `0xd0000` IO_BANK0,
   `0xe0000` SYS_RIO0, `0xf0000` PADS_BANK0) and bit-bangs I2C on GPIO10
   (SDA) / GPIO11 (SCL), polling status register 0x814E.
   How it stays out of the way of `Pi5Gpio`, which owns those blocks:
   * it checks `SYSINFO.CHIP_ID` (`0x?0001927`) at the configured BAR before
     writing anything;
   * it only claims GPIO10/11 when they are unconnected (FUNCSEL 5 with OE
     clear, or 0x1F), writes only their own `CTRL` and `PAD` registers, and
     changes the shared RIO `OUT`/`OE` registers only through the atomic
     SET/CLEAR aliases with bits 10/11 (as Pi5Gpio does), so neither driver can
     lose the other's bits;
   * GPIO27 (touch INT) is only read; no other pin is touched;
   * the original CTRL/PAD/OUT/OE state of GPIO10/11 is restored when the
     device stops.
   What it cannot prevent: a user-mode program opening GPIO10 or 11 through
   the Resource Hub proxy (`RHPX`, `Windows.Devices.Gpio`) would reconfigure
   them under the driver.
2. **ACPI (`ACPI\TPDK0911`), the proper stack.** With
   [`uefi/edk2-platforms-typixdeck-gt911-acpi.patch`](../uefi/edk2-platforms-typixdeck-gt911-acpi.patch)
   the firmware moves I2C1's `PinFunction` to GPIO10/11 and declares the touch
   controller with `I2cSerialBusV2(0x5D, 400 kHz, \_SB.RP1B.I2C1)` and
   `GpioInt(Edge, ActiveLow, \_SB.RP1B.GPI0){27}`. The driver then opens the
   I2C target through SpbCx (`Pi5I2c`) and wakes on the GPIO interrupt
   (`Pi5Gpio` is a GpioClx client with interrupt support). This path is
   compiled but has **never run**. The patch is board-specific (it gives up
   I2C1 on the header pins 3/5). Remove the root-enumerated device before
   booting such a firmware, or both modes will drive GPIO10/11.

HID report: 5 finger collections (tip switch, in range, contact id 0-15,
X 0-1023, Y 0-767 with physical size), scan time (100 us), contact count;
feature report 2 = Contact Count Maximum (5). Lifted contacts are reported
once with tip switch cleared. GT911 coordinates are scaled from the chip's
configured resolution to 1024x768, with optional swap/invert.

Safety: a self-healing crash guard skips hardware access for one boot after
two consecutive starts that did not survive 30 s (`StartGuard`, see
[Crash guard](#crash-guard-startguard)), and `Disable = 1` turns the driver
into a no-op without uninstalling it.

## Requirements

* Test signing on, a test certificate in `LocalMachine\My` (see
  [`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1) at the repository root).
* Root-enumerated mode: the RP1 GPIO driver (`ACPI\RPI0002`, Pi5Gpio) may be
  running or not; RP1 must be enumerated by the firmware (BAR1 at
  `0x1F_0000_0000` on CM5 with rpi5-uefi; check the memory resources of
  `ACPI\RPI0002\0`, first one minus `0xd0000`).
* On TypixDeck, `MUX_SEL` = 0 (Pi side) and the GT911 reset done by the ESP32
  firmware at power-up (it then answers at 0x5D).

## Build

On a Windows machine with VS 2022 (ARM64 C++ tools) and WDK 10.0.26100:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
```

`/W4 /WX`, KMDF 1.15, links `vhfkm.lib`. Output: `C:\build\touch-gt911\gt911touch\`.
More detail (prerequisites, signing at build time): [docs/BUILD.md](../docs/BUILD.md).

## Install (on the board, elevated)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\install.ps1 -Dir <dir with gt911touch.inf/.sys>
powershell -NoProfile -ExecutionPolicy Bypass -File tools\status.ps1          # short status
powershell -NoProfile -ExecutionPolicy Bypass -File tools\install.ps1 -Uninstall
```

`install.ps1` signs the package with the local test certificate, creates the
root device `Root\TypixDeckGt911` if it does not exist and runs
`pnputil /add-driver /install`. No reboot. Its own log goes to
`C:\ProgramData\Gt911Touch\install.log`. Step by step, including test
signing and the certificate: [docs/INSTALL.md](../docs/INSTALL.md).

## Settings and diagnostics

`HKLM\SYSTEM\CurrentControlSet\Services\Gt911Touch\Parameters` (DWORDs, read
at device start; restart the device after a change):

| Value | Default | Meaning |
|---|---|---|
| `SwapXY`, `InvertX`, `InvertY` | 0 | orientation fixes, applied before scaling |
| `PollIntervalMs` / `IdlePollIntervalMs` | 10 / 20 | poll period while touched / idle (root mode) |
| `HalfPeriodUs` | 2 | bit-bang half clock period (the PCIe register round trip adds ~1-2 us) |
| `I2cAddress` | 0 | 0 = probe 0x5D then 0x14 |
| `PhysWidthTenthMm` / `PhysHeightTenthMm` | 644 / 483 | physical size in the HID descriptor (3.17" 4:3 panel) |
| `Rp1Bar1High` / `Rp1Bar1Low` | 0x1F / 0 | RP1 BAR1 CPU physical address |
| `LogContacts`, `LogPath` | 0, `\??\C:\ProgramData\Gt911Touch\contacts.log` | 1 = append every contact report (stops at 4 MB). `LogPath` is a REG_SZ in NT form; the driver creates the last directory level if it is missing; if the file still cannot be opened logging stays off (`DiagLogStatus`) |
| `ForcePinClaim` | 0 | take GPIO10/11 even if another function is selected |
| `Disable` | 0 | 1 = load but do nothing |
| `StartGuard` | - | written by the driver: number of consecutive starts that touched hardware and did not run 30 s (0-2). 2 = safe mode on the next boot only. See [Crash guard](#crash-guard-startguard) |

The driver writes `Diag*` values next to them: `DiagState`, `DiagAck5D`,
`DiagAck14`, `DiagProductId`, `DiagFwVersion`, `DiagResX/Y`, `DiagSensorId`,
`DiagConfigVersion`, `DiagTouchNumber`, `DiagModuleSwitch1`, pin snapshots
(`DiagBoot*`, `DiagClaimed*`, `DiagNoAck*`, `DiagErr*`: CTRL/STATUS/PAD of
GPIO10/11/27 and RIO IN/OE/OUT), `DiagPolls`, `DiagReports`,
`DiagI2cErrors`, `DiagXferUs`, `DiagVhfStatus`, `DiagLogStatus` (only with `LogContacts` = 1),
`DiagStartGuardAtStart` (`StartGuard` as found at this start) and
`DiagSafeModeBoots` (how many starts were spent in safe mode in total).

### Crash guard (`StartGuard`)

The driver pokes RP1 registers directly in root mode, so a mistake there can
bug-check the machine during boot. To keep such a machine bootable without
locking users out of touch after an unrelated crash, `StartGuard` counts
consecutive starts that touched hardware and did not run 30 s:

| `StartGuard` at start | What the driver does | Value afterwards |
|---|---|---|
| 0 or 1 | writes `StartGuard + 1` (flushed to disk), then opens the bus, probes the chip, starts reporting | 0 after 30 s of running, after a clean probe/transport failure or a clean device stop; stays 1 or 2 if the machine dies first |
| 2 (or more) | **safe mode**: no hardware access, no touch screen this boot. `DiagState` = `safe mode this boot after N incomplete starts; hardware not touched; will retry next boot`, `DiagSafeModeBoots` + 1 | 1 after 30 s (or a clean stop); stays 2 if the machine dies first |

A driver that crashes the machine on every boot therefore ends up in this cycle:

1. boot 1: guard 0 -> 1, touches hardware, crash
2. boot 2: guard 1 -> 2, touches hardware, crash
3. boot 3: safe mode, no hardware access, machine comes up; after 30 s guard -> 1
4. boot 4: guard 1 -> 2, touches hardware, crash
5. boot 5: as boot 3, and so on

Every other boot (from boot 3 on) completes without the driver touching the
hardware, which leaves time to set `Disable = 1` or uninstall it. One unrelated
crash (another driver, power loss) only leaves `StartGuard` = 1 and the next
boot starts normally; two in a row cost one boot without touch, after which
the driver retries by itself. Nothing has to be reset by hand.

Recovery: to retry the hardware right away instead of waiting a boot, set
`StartGuard` = 0 and restart the device
(`pnputil /restart-device "ROOT\HIDCLASS\0000"`) or reboot. To stop the driver
from touching hardware at all, set `Disable` = 1. Drivers 0.1.0.1 / 0.1.0.2
treat any non-zero `StartGuard` as permanent safe mode; installing 0.1.0.3 on
such a machine retries the hardware once on the next start (an old value of 1
counts as one incomplete start).

If the chip is found but reports Sensor_ID 0xFF or resolution 0, it booted in
the abnormal state (INT high during reset); the driver says so in `DiagState`
and does not try to reset it.

## Checking orientation

Turn the contact log on (`LogContacts` = 1, restart the device), touch the four
corners of the panel, then read the end of
`C:\ProgramData\Gt911Touch\contacts.log` (`tools\status.ps1` prints it). Each line is
`<ms> st=<status> n=<count> id<k> raw=<chip x>,<chip y> hid=<x>,<y>`. Top-left
should give `hid` near `0,0`, bottom-right near `1023,767`. Fix with
`SwapXY` / `InvertX` / `InvertY` and restart the device
(`pnputil /restart-device "ROOT\HIDCLASS\0000"`). Set `LogContacts` back to 0
afterwards. The INF keeps existing values on reinstall, so a device that had
`LogContacts` = 1 from 0.1.0.1 keeps it until you change it.

## Known limitations

* Root mode polls: about 0.55 ms of CPU time per idle poll (1-byte read) every
  20 ms, roughly 2 ms per poll with one contact (estimated, not measured). The polling thread runs at
  `LOW_REALTIME_PRIORITY` with a high-resolution timer.
* The RP1 BAR address is a registry setting in root mode; a firmware that
  places RP1 elsewhere needs `Rp1Bar1High/Low` changed (the driver refuses to
  run if `CHIP_ID` does not match).
* The bit-banged bus has no arbitration against other masters; on TypixDeck
  the ESP32 reaches the touch I2C only when `MUX_SEL` = 1.
