# battery-stc3117: TypixDeck battery for Windows 11 ARM64

[繁體中文](README.zh-TW.md)

Licence: MIT ([LICENSE](../LICENSE) at the repository root), `SPDX-License-Identifier: MIT` in every file.

A KMDF **battery class miniport** (on top of the inbox `battc.sys`) that reads
the TypixDeck's **STC3117 fuel gauge** and shows it as a normal system
battery: percentage and charging / discharging state in the taskbar,
`GetSystemPowerStatus`, `Win32_Battery`, `powercfg /batteryreport`.
No user-mode component, no scheduled task.

> **Status: works on the device while charging** (0.1.0.1, 2026-12-01): gauge
> SOC read, charging + on-line reported, Windows battery APIs agree, 16 min
> with 0 I2C errors and no CPU change. **Not verified**: taskbar icon,
> unplugged/discharging path, accuracy of the percentage, sleep/resume,
> reboot. Details: [docs/BRINGUP_RESULTS.md](docs/BRINGUP_RESULTS.md).

## Hardware (TypixDeck 0720 carrier, CM5)

| | |
|---|---|
| Gauge | ST STC3117 (U53), I2C 0x70, 10 mOhm shunt (U37), powered from the pack (runs while the deck is off) |
| Bus on the CM5 side | module pins SDA0/SCL0 = **RP1 GPIO38 (SDA) / GPIO39 (SCL)** (CM5 datasheet 2.6.1); pull-ups 4.7k on the carrier + 1.8k in the module |
| Mux | TPG4899 (U71). `MUX_SEL` low (10k pull-down, power-on default) = CM5 side; high (set by the ESP32-S3 through its IO expander) = ESP32 side, and the gauge does not answer the CM5 |
| Other devices on GPIO38/39 | EMC2301 fan controller (0x2F), camera connector, a 4-pin header - none used by a Windows driver |
| Charger | SLM6610; its status pins only drive an LED, the CM5 cannot read them |
| VBUS / pack INA219s, CW2015 | on the ESP32-S3's own I2C bus, **not reachable from the CM5** |

The GT911 touch controller is on a different pin pair (GPIO10/11, IO bank 0)
and a different mux channel, so this driver and `touch-gt911` never share
pins or registers.

## How it works

* **Transport.** Root-enumerated device `Root\TypixDeckStc3117`. The driver
  maps the RP1 GPIO blocks of IO bank 2 (BAR1 + `0xd8000` IO_BANK2,
  `0xe8000` SYS_RIO2, `0xf8000` PADS_BANK2) after checking
  `SYSINFO.CHIP_ID`, and bit-bangs I2C (open drain via the RIO output-enable
  bit, ~100 kHz) exactly like `touch-gt911`. Pins are taken only if their
  function is NULL, SYS_RIO with output disabled, or FUNCSEL 3 (RP1 I2C6,
  which no Windows driver owns on rpi5-uefi: the DSDT lists I2C6 as a plain
  `RPI0005` device without the `RPI0050` CID and without `PinFunction`). The
  original pin state is restored on stop.
* **Read only.** Every poll reads ID (0x18), registers 0x00-0x0F and the
  gauge RAM 0x20-0x2F. **Nothing is ever written to the gauge.** The Linux
  driver and the ESP32 firmware share the gauge through a handshake in that
  RAM (byte 10 = `0x5D` "seeded", CRC-8 in byte 15); Windows only reads it.
* **Percentage.**
  * gauge running, RAM valid and seeded -> STC3117 `REG_SOC` (coulomb counter
    + voltage model), `DiagSocSource = 1`;
  * otherwise -> **estimate** from the terminal voltage, IR-corrected
    (`OCV = V - I x 140 mOhm`) on the 604070 rest-OCV curve that Linux and the
    ESP load into the gauge, `DiagSocSource = 2`. This can be tens of percent
    off while charging; it is only a fallback;
  * gauge not answering (mux on the ESP32 side): last values for
    `StaleSeconds` (300), `DiagSocSource = 3`, then "unknown".
  * Capacity in mWh = percent x `DesignCapacityMah` (2400) x
    `NominalVoltageMv` (3700). The gauge does not learn capacity, so
    full-charged capacity = design capacity.
* **Charging / AC.** The pack feeds the system (boost converter) and the
  charger feeds the pack node (no power path), so the gauge sees *charger
  current minus system load*:
  * `I > +20 mA` -> `BATTERY_CHARGING | BATTERY_POWER_ON_LINE`;
  * `I >= -80 mA` (charger carrying the load, pack full) -> `ON_LINE`;
  * otherwise -> `BATTERY_DISCHARGING`, AC off. Two agreeing polls are
    needed to change the AC decision.

  **Known limitation:** with the charger plugged in but a load larger than
  the charger can supply, Windows shows "on battery, discharging" (which is
  what the pack is doing). Telling "plugged in" apart in that case needs VBUS,
  which only the ESP32 can measure (see the design notes).
* **Rate** = V x I (mW, negative while discharging); remaining time =
  capacity / rate while discharging.
* **Notifications.** After each poll the driver calls
  `BatteryClassStatusNotify` when the tag, power state or data source changes,
  the capacity moves by >= 1 %, or a limit set by `SetStatusNotify` is
  crossed. Poll period 5 s (`PollIntervalSec`), from a normal-priority
  system thread that sleeps between polls; one poll is three short I2C reads
  (about 4-5 ms of bit-banging).

### How Windows decides the taskbar icon

The composite battery (`compbatt.sys`) adds up all batteries that report
`BATTERY_SYSTEM_BATTERY` and gives the power manager one status. The
percentage is the sum of `Capacity` over the sum of `FullChargedCapacity`. On
a system without an AC adapter device (no `ACPI0003` in this firmware), the AC
line status - the plug on the icon and `ACLineStatus` - comes from
`BATTERY_POWER_ON_LINE` in the battery's `PowerState`; the charging bolt from
`BATTERY_CHARGING`. A separate AC adapter device is therefore not needed.
`BATTERY_CRITICAL` would make Windows run the critical battery action
immediately; **this driver never sets it**.

## Safety

* **Crash guard** (`StartGuard`, same as `touch-gt911`): a start that touches
  hardware raises `StartGuard`; 30 s later (or on a clean stop or clean
  failure) it is lowered. Two incomplete starts in a row -> the next boot runs
  in safe mode (no hardware access, no battery shown) and then retries.
* I2C errors never fail the device: the last values are kept, then reported
  as unknown. Clock stretching and bus recovery are bounded (2 ms, 9 clocks).
* **Critical battery action.** When the battery reaches the critical level
  (default 5 %) Windows runs the scheme's critical action, which is Sleep,
  Hibernate or Shut down depending on the scheme (Hibernate turns into a
  shutdown when hibernation is off, as in `docs/INSTALL.md`). A wrong low
  reading would therefore power the deck off. Until the percentage is verified on the real pack,
  `tools/install.ps1` sets the critical action (AC and DC, every power scheme)
  to **Do nothing** and saves the old values; `tools/uninstall.ps1` restores
  them. Use `-KeepPowerPolicy` to leave the policy alone. To change it by
  hand: `powercfg /setdcvalueindex SCHEME_CURRENT SUB_BATTERY BATACTIONCRIT 0`
  then `powercfg /setactive SCHEME_CURRENT` (0 nothing, 1 sleep, 2 hibernate,
  3 shut down). With "Do nothing", an empty pack ends in the pack's own
  under-voltage cut-off - save your work when the low-battery warning shows.
* `Disable = 1` in the Parameters key makes the driver load without touching
  hardware.

## Build

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\build.ps1 -Output C:\build\battery-stc3117
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\build.ps1 -Output C:\build\battery-stc3117-analyze -Analyze
```

Same requirements as [docs/BUILD.md](../docs/BUILD.md). Links `battc.lib`
and `wmilib.lib`. Package: `<Output>\stc3117batt\`.

## Install / status / remove (on the device, elevated)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1          # once per device
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\install.ps1 -Dir C:\build\battery-stc3117\stc3117batt
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\status.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\uninstall.ps1
```

No reboot needed. Logs: `C:\ProgramData\Stc3117Batt\install.log`.

## Settings (`HKLM\SYSTEM\CurrentControlSet\Services\Stc3117Batt\Parameters`, REG_DWORD)

| Value | Default | Meaning |
|---|---|---|
| `Disable` | 0 | 1 = load without touching hardware |
| `Rp1Bar1High` / `Rp1Bar1Low` | 0x1f / 0 | RP1 BAR1 physical address |
| `HalfPeriodUs` | 5 | half SCL period (2-50) |
| `PollIntervalSec` | 5 | poll period (2-60) |
| `StaleSeconds` | 300 | keep the last reading while the gauge is unreachable |
| `DesignCapacityMah` / `NominalVoltageMv` | 2400 / 3700 | pack |
| `SenseMicroOhm` | 10000 | shunt |
| `RintMilliOhm` | 140 | pack resistance (estimate only) |
| `ChargeThresholdMa` / `OnlineThresholdMa` | 20 / 80 | see "Charging / AC" |
| `UseVoltageEstimate` | 1 | 0 = report unknown instead of an estimate when unseeded |
| `AcceptI2c6Function` | 1 | 0 = refuse pins left on FUNCSEL 3 |
| `ForcePinClaim` | 0 | 1 = take the pins whatever their function |
| `ProbeOnly` | 0 | 1 = map RP1 and record the GPIO38/39 state in `DiagBoot*`, claim nothing, no I2C (read-only pre-check) |

Changes apply when the device restarts (`pnputil /restart-device`).

## Diagnostics (same key)

`DiagState`, `DiagSocSource` (0 unknown, 1 gauge, 2 estimate, 3 stale),
`DiagPercent`, `DiagVoltageMv`, `DiagCurrentMa` (+ = charging),
`DiagTemperatureC`, `DiagGaugeMode`/`Ctrl`/`RawSoc`/`Counter`/`OcvMv`,
`DiagRamValid`, `DiagSeeded`, `DiagPowerState`, `DiagCapacityMwh`,
`DiagRateMw`, `DiagOnline`, `DiagTag`, `DiagPolls`, `DiagI2cErrors`,
`DiagLastError`, `DiagXferUs`, pin dumps `DiagBoot*` / `DiagClaimed*` /
`DiagErr*` (`status.ps1 -Pins`), `StartGuard`.

## Not done / to verify on the device

* Everything at runtime (first boot: `DiagState = gauge OK`, `DiagSeeded`,
  percentage against Linux / the ESP32 screen, sign of the current while
  charging, `ACLineStatus`, taskbar icon).
* Whether firmware leaves GPIO38/39 on FUNCSEL 3 or NULL (`DiagBoot*`).
* Sleep / resume.
* ESP32 USB CDC as a second source for VBUS (AC detection under heavy load).

## Credits

Battery-class structure after Microsoft's
[simbatt](https://github.com/microsoft/Windows-driver-samples/tree/main/simbatt)
sample (Ms-PL); no sample code is copied. STC3117 register usage and the
battery curve come from the TypixDeck Linux driver (GPL-2.0, mainline
`stc3117_fuel_gauge.c` with fixes); only facts (register addresses,
conversion factors, table values) are reused.
