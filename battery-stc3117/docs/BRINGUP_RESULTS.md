# Bring-up results (2026-12-01)

[繁體中文摘要在下方](#繁體中文摘要)

Device: TypixDeck 0720 carrier, CM5 Lite, Windows 11 ARM64 26200, rpi5-uefi
(ACPI mode) with the experimental RP1 drivers, GT911 touch driver, V3D DPI
display driver and DWC2 USB driver running. Driver `stc3117batt` 0.1.0.1,
test-signed, installed with `tools/install.ps1`, no reboot. The deck was on
its charger the whole time. Times below are the device's local clock.

## Before installing

* A 13-minute baseline before touching anything: same boot, display adapter
  OK at every check, CPU 3-4 %.
* RP1 I2C6 (`ACPI\RPI0005\6`) has no driver (problem code 28): nobody owns
  the controller behind GPIO38/39.
* Read-only pin check with `ProbeOnly = 1` (added for this purpose: maps RP1,
  records `DiagBoot*`, claims nothing, no I2C):
  `CHIP_ID = 0x20001927`; GPIO38/39 `CTRL = 0x9F` (FUNCSEL 0x1F = NULL),
  `PAD = 0xD6` (input enabled, output disabled, pull-down), both lines read
  high (bus idle), RIO OE bits for 38/39 clear. The pins were free.

## Result: works

First reading 15 s after switching `ProbeOnly` to 0 (`pnputil /restart-device`):

| Item | Value |
|---|---|
| `DiagState` | `gauge OK` |
| Source | 1 = gauge SOC; RAM valid, **seeded** (`0x5D` mark present), `MODE = 0x10` (GG_RUN, mixed mode), `CTRL = 0x01` (no BATFAIL/PORDET) |
| Percentage | 28 % |
| Voltage / current | 3720 mV / +569 mA (charging), 41 degC |
| PowerState | 5 = `ON_LINE | CHARGING` |
| `Win32_Battery` | 28 %, BatteryStatus 2 (AC) |
| `root\wmi BatteryStatus` | Charging True, Discharging False, PowerOnline True, RemainingCapacity 2495 mWh, ChargeRate 1882 mW, Voltage 3720 |
| `GetSystemPowerStatus` | AC online, BatteryFlag 0x08 (charging) |
| `powercfg /batteryreport` | battery "TypixDeck battery (STC3117)", TypixNode, LION, design = full = 8880 mWh |

15-minute observation (sample every ~2.5 min):

| Time | % | mV | mA | PowerState | I2C errors | CPU % | display adapter |
|---|---|---|---|---|---|---|---|
| 07:05 | 29 | 3720 | +550 | 5 | 0 | 4 | OK |
| 07:07 | 30 | 3731 | +475 | 5 | 0 | 3 | OK |
| 07:10 | 31 | 3737 | +550 | 5 | 0 | 4 | OK |
| 07:12 | 32 | 3744 | +558 | 5 | 0 | 2 | OK |
| 07:15 | 33 | 3748 | +510 | 5 | 0 | 3 | OK |
| 07:17 | 34 | 3709 | +428 | 5 | 0 | 3 | OK |

* 189 polls, **0 I2C errors**, i.e. the mux was never switched to the ESP32
  side during the window. One poll (three reads) takes ~3.1 ms; worst case
  seen 16.6 ms (preemption during bit-banging, harmless).
* CPU total unchanged from the baseline (2-4 %).
* +6 % in 16 min at ~0.5 A matches coulomb counting on 2400 mAh
  (0.5 A x 16 min = 133 mAh = 5.6 %).
* 8 `BatteryClassStatusNotify` calls in 16 min (one per percent step).
* `StartGuard` back to 0; no bugcheck, same boot throughout; touch, USB,
  Wi-Fi and the display adapter stayed OK.
* Critical battery action was "shut down" (3) on AC and DC in all three
  schemes; it is now "do nothing", originals saved for `uninstall.ps1`.

## Not verified

* **Taskbar icon**: needs someone looking at the screen.
* **Discharging / unplugged path** (`DISCHARGING`, AC offline, remaining
  time) and the `OnlineThresholdMa` heuristic: the charger stayed connected.
* **Accuracy of the percentage**: not compared with the ESP32 screen or
  Linux. Note the gauge's REG_OCV read 3694 mV, which the 604070 curve puts
  near 18 %, against a gauge SOC of 34 %; REG_OCV is known to lag while
  charging (see the Linux driver notes), so this is not a contradiction by
  itself, but it should be checked at rest.
* Behaviour while the ESP32 holds the mux (stale -> unknown).
* Sleep / resume, reboot with the driver installed (boot-time start).

## 繁體中文摘要

* 安裝前觀察 13 分鐘基準（同一次開機、顯示卡 OK、CPU 3–4%）；I2C6 無驅動；用 `ProbeOnly=1`
  只讀確認 GPIO38/39 為 NULL 功能、未驅動、線路為高（匯流排閒置）。
* `install.ps1` 免重開機；第一次讀值：晶片 SOC（已播種）28%、3720 mV、+569 mA、
  PowerState 5（接電＋充電）；Win32_Battery、root\wmi、GetSystemPowerStatus、batteryreport 一致。
* 觀察 16 分鐘：28→34%（與 0.5 A 庫侖計一致）、189 次輪詢 **0 次 I2C 錯誤**（期間 MUX 沒被
  ESP 切走）、CPU 與基準相同、無當機、StartGuard 歸 0、觸控／USB／Wi-Fi／顯示卡都正常。
* 未驗證：工作列圖示（要看螢幕）、拔電放電路徑、百分比準確度（REG_OCV 3694 mV 對應約 18%，
  與 SOC 34% 有落差，充電中 REG_OCV 本來就滯後，需靜置時對照）、ESP 持有 MUX 時的行為、
  睡眠喚醒、重開機後自動啟動。
