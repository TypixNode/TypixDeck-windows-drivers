# battery-stc3117：TypixDeck 電池（Windows 11 ARM64）

[English](README.md)

授權：MIT（存放庫根目錄 [LICENSE](../LICENSE)），每個檔案都有 `SPDX-License-Identifier: MIT`。

KMDF **電池類別 miniport**（掛在系統內建的 `battc.sys` 上），讀 TypixDeck 板上的
**STC3117 電量計**，讓 Windows 把它當成一般系統電池：工作列顯示百分比與充電／放電、
`GetSystemPowerStatus`、`Win32_Battery`、`powercfg /batteryreport` 都看得到。
沒有使用者模式程式，也沒有排程工作。

> **狀態：實機充電中可用**（0.1.0.1，2026-12-01）：讀到晶片 SOC、回報充電＋接電，
> Windows 各電池 API 一致，16 分鐘 0 次 I2C 錯誤、CPU 無變化。**未驗證**：工作列圖示、
> 拔電放電路徑、百分比準確度、睡眠喚醒、重開機。詳見 [docs/BRINGUP_RESULTS.md](docs/BRINGUP_RESULTS.md)。

## 硬體（TypixDeck 0720 載板，CM5）

| | |
|---|---|
| 電量計 | ST STC3117（U53），I2C 0x70，10 mΩ 分流電阻（U37），由電池直接供電（關機也在計量） |
| CM5 端匯流排 | 模組 SDA0/SCL0 腳 = **RP1 GPIO38（SDA）／GPIO39（SCL）**（CM5 datasheet 2.6.1）；載板 4.7k 上拉 + 模組內 1.8k |
| 多工器 | TPG4899（U71）。`MUX_SEL` 低（10k 下拉，上電預設）= CM5 側；高（ESP32-S3 經 IO 擴展器設定）= ESP32 側，此時 CM5 讀不到電量計 |
| GPIO38/39 上的其他裝置 | EMC2301 風扇控制（0x2F）、相機排線座、4P 外接座，Windows 都沒有驅動在用 |
| 充電 IC | SLM6610；狀態腳只接 LED，CM5 讀不到 |
| VBUS／電池 INA219、CW2015 | 在 ESP32-S3 自己的 I2C 上，**CM5 碰不到** |

GT911 觸控在另一組腳（GPIO10/11，IO bank 0）和另一個 MUX 通道，本驅動與
`touch-gt911` 不共用腳位也不共用暫存器。

## 運作方式

* **傳輸**：root-enumerated 裝置 `Root\TypixDeckStc3117`。先核對 `SYSINFO.CHIP_ID`，
  再映射 RP1 IO bank 2（BAR1 + `0xd8000` IO_BANK2、`0xe8000` SYS_RIO2、
  `0xf8000` PADS_BANK2），跟 `touch-gt911` 一樣用 RIO 輸出致能位元模擬開汲極、
  bit-bang 約 100 kHz I2C。腳位功能必須是 NULL、輸出未致能的 SYS_RIO，或 FUNCSEL 3
  （RP1 I2C6；rpi5-uefi 的 DSDT 把 I2C6 宣告成沒有 `RPI0050` CID、沒有 `PinFunction`
  的 `RPI0005`，Windows 上沒有驅動擁有它）才會接手；停止時還原原狀。
* **只讀**：每次輪詢讀 ID（0x18）、0x00–0x0F、電量計 RAM 0x20–0x2F。
  **絕不寫電量計任何暫存器。** Linux 驅動與 ESP32 韌體靠這塊 RAM 握手
  （byte 10 = `0x5D` 表示已播種、byte 15 為 CRC-8），Windows 只讀不寫。
* **百分比**：
  * 電量計在跑、RAM 有效且已播種 → 用 STC3117 的 `REG_SOC`（庫侖計＋電壓模型），
    `DiagSocSource = 1`；
  * 否則 → 由端電壓**估算**（`OCV = V − I × 140 mΩ`，查 Linux／ESP 寫進電量計的那條
    604070 靜置 OCV 曲線），`DiagSocSource = 2`。充電中可能差到數十個百分點，只是備援；
  * 電量計不回應（MUX 在 ESP32 側）：沿用最後讀值 `StaleSeconds`（300 秒），
    `DiagSocSource = 3`，之後回報「未知」。
  * 容量 mWh = 百分比 × `DesignCapacityMah`（2400）× `NominalVoltageMv`（3700）。
    電量計不會學習容量，所以滿充容量 = 設計容量。
* **充電／外接電源**：系統由電池經升壓供電、充電 IC 接在電池節點（沒有 power path），
  電量計量到的是「充電電流 − 系統負載」：
  * `I > +20 mA` → `BATTERY_CHARGING | BATTERY_POWER_ON_LINE`；
  * `I ≥ −80 mA`（充電 IC 扛著負載、電池已滿）→ `ON_LINE`；
  * 其他 → `BATTERY_DISCHARGING`、未接電源。AC 判定要連續兩次一致才改變。

  **已知限制**：插著充電器但負載大於充電能力時，Windows 會顯示「使用電池、放電中」
  （電池確實在放電）。要分辨這種情況需要 VBUS，只有 ESP32 量得到（見設計文件）。
* **Rate** = V × I（mW，放電為負）；放電時剩餘時間 = 容量 ÷ rate。
* **通知**：每次輪詢後，tag、PowerState、資料來源有變，容量變動 ≥ 1%，或跨過
  `SetStatusNotify` 設的門檻時呼叫 `BatteryClassStatusNotify`。輪詢週期 5 秒
  （`PollIntervalSec`），一般優先權系統執行緒、兩次輪詢之間睡眠；每次輪詢是三段短 I2C
  讀取（bit-bang 約 4–5 ms）。

### Windows 怎麼決定工作列圖示

複合電池（`compbatt.sys`）把所有設了 `BATTERY_SYSTEM_BATTERY` 的電池加總後交給電源管理員。
百分比 = Σ`Capacity` ÷ Σ`FullChargedCapacity`。系統沒有 AC adapter 裝置時（這套韌體沒有
`ACPI0003`），插頭圖示與 `ACLineStatus` 取自電池 `PowerState` 的 `BATTERY_POWER_ON_LINE`，
閃電圖示取自 `BATTERY_CHARGING`，所以不需要另外做 AC adapter 裝置。
`BATTERY_CRITICAL` 會讓 Windows 立刻執行「電量嚴重不足動作」，**本驅動永遠不設**。

## 安全機制

* **開機保護**（`StartGuard`，與 `touch-gt911` 相同）：碰硬體的啟動先把 `StartGuard` 加一，
  30 秒後（或乾淨停止／乾淨失敗時）降回。連續兩次沒完成 → 下一次開機進安全模式
  （不碰硬體、不顯示電池），再下一次重試。
* I2C 錯誤不會讓裝置失敗：保留最後讀值，過期後回報未知。clock stretching 與匯流排解鎖
  都有上限（2 ms、9 個時脈）。
* **電量嚴重不足動作**：電量到臨界值（預設 5%）時 Windows 執行電源計畫的嚴重不足動作，
  依計畫是睡眠、休眠或關機（休眠被關掉時——`docs/INSTALL.md` 就是關掉的——休眠會變成關機）。
  讀值錯誤偏低就會讓機器關掉。在實機驗證百分比之前，`tools/install.ps1` 會把所有電源
  計畫的 AC/DC 嚴重不足動作設成**不執行任何動作**並備份原值，`tools/uninstall.ps1` 還原；
  加 `-KeepPowerPolicy` 則不動。手動改：
  `powercfg /setdcvalueindex SCHEME_CURRENT SUB_BATTERY BATACTIONCRIT 0` 再
  `powercfg /setactive SCHEME_CURRENT`（0 不動作、1 睡眠、2 休眠、3 關機）。
  設成不動作時，電池真的用完會由電池保護板斷電——看到低電量警告請先存檔。
* Parameters 機碼設 `Disable = 1`：驅動照樣載入但完全不碰硬體。

## 編譯

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\build.ps1 -Output C:\build\battery-stc3117
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\build.ps1 -Output C:\build\battery-stc3117-analyze -Analyze
```

需求同 [docs/BUILD.md](../docs/BUILD.md)，另連結 `battc.lib`、`wmilib.lib`。
產物在 `<Output>\stc3117batt\`。

## 安裝／狀態／移除（目標機上，系統管理員）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1          # 每台機器一次
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\install.ps1 -Dir C:\build\battery-stc3117\stc3117batt
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\status.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File battery-stc3117\tools\uninstall.ps1
```

不需重開機。紀錄檔：`C:\ProgramData\Stc3117Batt\install.log`。

## 設定與診斷

設定與診斷值都在 `HKLM\SYSTEM\CurrentControlSet\Services\Stc3117Batt\Parameters`，
項目與預設值見 [README.md](README.md#settings-hklmsystemcurrentcontrolsetservicesstc3117battparameters-reg_dword)。
`status.ps1` 會列出全部 `Diag*`、`GetSystemPowerStatus`、`Win32_Battery` 與目前的
嚴重不足動作；`-Pins` 加印腳位暫存器、`-Watch 5` 每 5 秒更新。

## 尚未完成／待實機驗證

* 所有執行時行為（首次開機 `DiagState = gauge OK`、`DiagSeeded`、百分比與 Linux／ESP32 螢幕
  對照、充電時電流正負、`ACLineStatus`、工作列圖示）。
* 韌體開機後 GPIO38/39 停在 FUNCSEL 3 還是 NULL（看 `DiagBoot*`）。
* 睡眠／喚醒。
* 用 ESP32 USB CDC 取 VBUS 當第二資料來源（重負載下的外接電源判斷）。

## 來源

電池類別的骨架參考 Microsoft [simbatt](https://github.com/microsoft/Windows-driver-samples/tree/main/simbatt)
範例（Ms-PL），未複製範例程式碼。STC3117 暫存器用法與電池曲線取自 TypixDeck Linux 驅動
（GPL-2.0，主線 `stc3117_fuel_gauge.c` 加修正），只沿用事實（暫存器位址、換算係數、表格數值）。
