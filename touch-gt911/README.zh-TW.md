# touch-gt911：Windows 11 ARM64 的 Goodix GT911 觸控螢幕驅動

[English](README.md)

授權：MIT（存放庫根目錄的 [LICENSE](../LICENSE)），每個檔案都有 `SPDX-License-Identifier: MIT`。

KMDF 驅動，讀取 Goodix GT911 電容觸控晶片，透過 Virtual HID Framework（VHF，
`vhf.sys` 當下層篩選驅動）在 Windows 裡呈現成標準的 **HID 觸控螢幕**
（Digitizer page、Touch Screen usage、5 點）。Windows 會出現「HID-compliant
touch screen」，把內建螢幕當成觸控顯示器；不需要任何使用者模式程式。

為 **TypixDeck** 載板寫的（Raspberry Pi CM5、3.2 吋 1024x768 DPI 螢幕、GT911 接
RP1 GPIO10/11、INT 接 GPIO27），但 HID 與 GT911 的部分是通用的。

## 狀態

測試系統：Compute Module 5 Lite（BCM2712 D0）＋ TypixDeck 0720 載板，Windows 11
ARM64 26200，damian5466/rpi5-uefi 21c5034 ＋
[rpi-windows-arm64-drivers](https://github.com/TypixNode/rpi-windows-arm64-drivers) 的
`uefi/edk2-platforms-cm5-wifi-base.patch` ＋（尚未公開的）RP1 DPI GOP 修補，ACPI 模式，
damian5466 的「experimental」RP1 驅動（Pi5Gpio、Pi5I2c），驅動版本 0.1.0.1，測試簽章。
那一版預設開著觸控記錄檔；0.1.0.2 改了記錄檔預設（關閉、換路徑）並會自動建立記錄檔目錄。
0.1.0.3（本原始碼）讓當機保護會自己復原（見[當機保護](#當機保護startguard)）：0.1.0.1、0.1.0.2
只要驅動啟動後 30 秒內整台機器當掉一次（就算是別的驅動造成的），就會永遠停在安全模式。
0.1.0.2、0.1.0.3 都已編譯，但還沒在實機上跑過。

| 功能 | 狀態 |
|---|---|
| 以 RP1 GPIO10/11 模擬 I2C 和 GT911 通訊（root 列舉裝置） | **可用**：0x5D 有 ACK，product id `911`、韌體 0x1060、設定解析度 1024x768、Sensor_ID 0、設定版本 0x47、5 點；讀 1 byte 暫存器約 0.55 ms |
| Windows 認得觸控螢幕 | **可用**：`HID-compliant touch screen` 已啟動，`GetSystemMetrics(SM_DIGITIZER)` = 0xC1（內建觸控、多點、就緒），`SM_MAXIMUMTOUCHES` = 5 |
| 從晶片讀觸控點 | 單點**可用**（0.1.0.1 的觸控記錄檔裡看得到） |
| 觸控實際操作桌面 | **可用**：實機用手指點選、登入、操作桌面正常（四角座標未逐點量測） |
| 2–5 點同時觸控 | **未測** |
| ACPI 節點＋SPB 傳輸（`ACPI\TPDK0911`、I2C1 控制器、GPIO27 GpioInt） | **未測**：只編譯過，需要下方的韌體修補 |
| 中斷驅動回報 | root 模式**沒有**（觸控中 10 ms、閒置 20 ms 輪詢）；ACPI 模式已實作但未測 |
| 睡眠／喚醒 | **未測** |
| 裝置認證（THQA）feature report | **沒有**；沒有它 Windows 也接受這個 digitizer |
| 重置／重新設定 GT911 | 刻意**不做**：TypixDeck 上 reset 腳歸 ESP32 協處理器管 |

## 運作方式

同一個二進位檔有兩種傳輸，依裝置資源自動選：

1. **Root 列舉（`Root\TypixDeckGt911`），不改韌體、不用重開機。**
   rpi5-uefi 的 ACPI 把每一個 RP1 header I2C 控制器都綁到標準 40-pin 腳位：
   I2C1 的 `PinFunction` 在 GPIO2/3、I2C0 在 8/9、I2C2 在 4/5、I2C3 在 6/7
   （`Rp1Peripherals.asi`）。TypixDeck 上這些腳是 DPI 影像訊號，而 GPIO10/11
   （RP1 alt3 = I2C1，見 `pinctrl-rp1.c`）沒有任何 ACPI 宣告的控制器走得到。
   所以這個模式直接映射 RP1 GPIO 暫存器區（BAR1 + `0xd0000` IO_BANK0、
   `0xe0000` SYS_RIO0、`0xf0000` PADS_BANK0），在 GPIO10（SDA）／GPIO11（SCL）
   上用軟體模擬 I2C，輪詢狀態暫存器 0x814E。
   如何不和擁有這些暫存器的 `Pi5Gpio` 打架：
   * 寫任何東西之前先確認設定的 BAR 上 `SYSINFO.CHIP_ID` 是 `0x?0001927`；
   * 只在 GPIO10/11 沒人用時才接手（FUNCSEL 5 且 OE 清除，或 0x1F），只寫這兩腳
     自己的 `CTRL`、`PAD` 暫存器；共用的 RIO `OUT`／`OE` 只透過原子 SET／CLEAR
     別名寫 bit 10/11（Pi5Gpio 也是這樣做），兩邊都不會吃掉對方的位元；
   * GPIO27（觸控 INT）只讀不寫，其他腳一律不碰；
   * 裝置停止時把 GPIO10/11 的 CTRL／PAD／OUT／OE 還原成接手前的樣子。
   擋不住的情況：使用者程式透過 Resource Hub proxy（`RHPX`、`Windows.Devices.Gpio`）
   打開 GPIO10 或 11，會在驅動底下改掉腳位設定。
2. **ACPI（`ACPI\TPDK0911`），正規架構。** 套用
   [`uefi/edk2-platforms-typixdeck-gt911-acpi.patch`](../uefi/edk2-platforms-typixdeck-gt911-acpi.patch)
   後，韌體把 I2C1 的 `PinFunction` 改到 GPIO10/11，並宣告觸控晶片
   `I2cSerialBusV2(0x5D, 400 kHz, \_SB.RP1B.I2C1)` 與
   `GpioInt(Edge, ActiveLow, \_SB.RP1B.GPI0){27}`。驅動經 SpbCx（`Pi5I2c`）開
   I2C target，靠 GPIO 中斷喚醒（`Pi5Gpio` 是支援中斷的 GpioClx client）。這條
   路徑**只編譯過、從沒跑過**。這個修補是板子專用的（header 3/5 腳就沒有 I2C1 了）。
   開這種韌體之前要先移除 root 列舉裝置，否則兩種模式會同時驅動 GPIO10/11。

HID report：5 個手指 collection（tip switch、in range、contact id 0–15、X 0–1023、
Y 0–767 含實體尺寸）、scan time（100 µs）、contact count；feature report 2 =
Contact Count Maximum（5）。抬起的手指會再送一次 tip 清除的報告。GT911 座標從晶片
設定的解析度縮放到 1024x768，可選擇 swap／invert。

保護機制：連續兩次啟動都沒撐過 30 秒，下一次開機就完全不碰硬體，之後會自己再試
（`StartGuard`，見[當機保護](#當機保護startguard)）；`Disable = 1` 讓驅動載入但什麼都不做，
不用解除安裝。

## 需求

* 開啟測試簽章，`LocalMachine\My` 裡要有測試憑證（見
  存放庫根目錄的 [`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1)）。
* Root 模式：RP1 GPIO 驅動（`ACPI\RPI0002`，Pi5Gpio）有沒有在跑都可以；RP1 要被
  韌體列舉（CM5 + rpi5-uefi 的 BAR1 在 `0x1F_0000_0000`；可查 `ACPI\RPI0002\0`
  的第一個記憶體資源減 `0xd0000`）。
* TypixDeck 上 `MUX_SEL` = 0（Pi 側），GT911 由 ESP32 韌體在上電時重置（之後在 0x5D 應答）。

## 編譯

在裝有 VS 2022（ARM64 C++ 工具）與 WDK 10.0.26100 的 Windows 上：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
```

`/W4 /WX`、KMDF 1.15、連結 `vhfkm.lib`。輸出在 `C:\build\touch-gt911\gt911touch\`。
細節（需求、編譯時簽章）見 [docs/BUILD.md](../docs/BUILD.md)。

## 安裝（在板子上，系統管理員）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\install.ps1 -Dir <放 gt911touch.inf/.sys 的目錄>
powershell -NoProfile -ExecutionPolicy Bypass -File tools\status.ps1          # 簡短狀態
powershell -NoProfile -ExecutionPolicy Bypass -File tools\install.ps1 -Uninstall
```

`install.ps1` 用本機測試憑證簽章，沒有 `Root\TypixDeckGt911` 裝置就建立一個，再執行
`pnputil /add-driver /install`。不用重開機。安裝記錄寫在
`C:\ProgramData\Gt911Touch\install.log`。含測試簽章與憑證的完整步驟見
[docs/INSTALL.md](../docs/INSTALL.md)。

## 設定與診斷

`HKLM\SYSTEM\CurrentControlSet\Services\Gt911Touch\Parameters`（DWORD，裝置啟動時讀；
改完要重啟裝置）：

| 值 | 預設 | 意義 |
|---|---|---|
| `SwapXY`、`InvertX`、`InvertY` | 0 | 方向修正，在縮放前套用 |
| `PollIntervalMs`／`IdlePollIntervalMs` | 10／20 | 觸控中／閒置的輪詢週期（root 模式） |
| `HalfPeriodUs` | 2 | 模擬 I2C 的半週期（PCIe 暫存器來回另加約 1–2 µs） |
| `I2cAddress` | 0 | 0 = 先試 0x5D 再試 0x14 |
| `PhysWidthTenthMm`／`PhysHeightTenthMm` | 644／483 | HID descriptor 的實體尺寸（3.17 吋 4:3 面板） |
| `Rp1Bar1High`／`Rp1Bar1Low` | 0x1F／0 | RP1 BAR1 的 CPU 實體位址 |
| `LogContacts`、`LogPath` | 0、`\??\C:\ProgramData\Gt911Touch\contacts.log` | 1 = 每筆觸控報告附加到記錄檔（滿 4 MB 停止）。`LogPath` 是 NT 格式的 REG_SZ；最後一層目錄不存在時驅動會自己建；檔案仍開不了就不記錄（看 `DiagLogStatus`） |
| `ForcePinClaim` | 0 | 就算 GPIO10/11 被選成別的功能也硬接手 |
| `Disable` | 0 | 1 = 載入但不做事 |
| `StartGuard` | - | 由驅動寫入：連續幾次「碰了硬體卻沒撐過 30 秒」的啟動（0–2）。2 = 只有下一次開機進安全模式。見[當機保護](#當機保護startguard) |

驅動在同一個機碼寫 `Diag*` 值：`DiagState`、`DiagAck5D`、`DiagAck14`、`DiagProductId`、
`DiagFwVersion`、`DiagResX/Y`、`DiagSensorId`、`DiagConfigVersion`、`DiagTouchNumber`、
`DiagModuleSwitch1`、腳位快照（`DiagBoot*`、`DiagClaimed*`、`DiagNoAck*`、`DiagErr*`：
GPIO10/11/27 的 CTRL／STATUS／PAD 與 RIO IN／OE／OUT）、`DiagPolls`、`DiagReports`、
`DiagI2cErrors`、`DiagXferUs`、`DiagVhfStatus`、`DiagLogStatus`（只有 `LogContacts` = 1 時）、
`DiagStartGuardAtStart`（這次啟動時讀到的 `StartGuard`）、`DiagSafeModeBoots`（累計幾次啟動進了安全模式）。

### 當機保護（`StartGuard`）

root 模式下驅動直接寫 RP1 暫存器，寫錯可能在開機時讓整台機器藍屏。為了讓這種機器還開得起來，
又不會因為一次不相干的當機就讓使用者永遠沒有觸控，`StartGuard` 記錄「連續幾次碰了硬體卻沒撐過
30 秒」的啟動：

| 啟動時的 `StartGuard` | 驅動做什麼 | 之後的值 |
|---|---|---|
| 0 或 1 | 先寫入 `StartGuard + 1`（立刻寫入磁碟），再開匯流排、偵測晶片、開始回報 | 跑滿 30 秒、匯流排／偵測正常失敗、或裝置正常停止時寫 0；機器先當掉就停在 1 或 2 |
| 2（或以上） | **安全模式**：這次開機不碰硬體、沒有觸控。`DiagState` = `safe mode this boot after N incomplete starts; hardware not touched; will retry next boot`，`DiagSafeModeBoots` 加 1 | 30 秒後（或正常停止時）寫 1；機器先當掉就停在 2 |

所以一個每次開機都讓機器當掉的驅動，會進入這個循環：

1. 第 1 次開機：0 → 1，碰硬體，當機
2. 第 2 次開機：1 → 2，碰硬體，當機
3. 第 3 次開機：安全模式，不碰硬體，機器正常開起來；30 秒後 → 1
4. 第 4 次開機：1 → 2，碰硬體，當機
5. 第 5 次開機：同第 3 次，以此類推

從第 3 次開機起，每兩次就有一次驅動完全不碰硬體、能正常開機，可以趁機設 `Disable = 1` 或解除安裝。
一次不相干的當機（別的驅動、斷電）只會留下 `StartGuard` = 1，下次開機照常啟動；連續兩次也只少一次
開機的觸控，之後驅動自己會再試，不需要手動重設。

復原：想馬上重試、不等下一次開機，就把 `StartGuard` 設 0，再重啟裝置
（`pnputil /restart-device "ROOT\HIDCLASS\0000"`）或重開機。要讓驅動完全不碰硬體就設 `Disable` = 1。
0.1.0.1／0.1.0.2 只要 `StartGuard` 不是 0 就永遠停在安全模式；在這種機器上裝 0.1.0.3，下次啟動會
重試一次硬體（舊的 1 算一次未完成的啟動）。

若晶片有應答但 Sensor_ID 是 0xFF 或解析度是 0，表示它以異常狀態開機（重置時 INT 為高），
驅動會在 `DiagState` 寫明，不會嘗試重置。

## 檢查方向

先打開觸控記錄（`LogContacts` = 1，重啟裝置），摸螢幕四個角，再看
`C:\ProgramData\Gt911Touch\contacts.log` 最後幾行（`tools\status.ps1` 會印出來）。每行格式
`<ms> st=<狀態> n=<點數> id<k> raw=<晶片 x>,<晶片 y> hid=<x>,<y>`。左上角的 `hid`
應接近 `0,0`，右下角接近 `1023,767`。不對就調 `SwapXY`／`InvertX`／`InvertY`，再重啟裝置
（`pnputil /restart-device "ROOT\HIDCLASS\0000"`）。調完把 `LogContacts` 設回 0。
INF 重裝時會保留既有值，所以裝過 0.1.0.1、`LogContacts` = 1 的裝置會維持 1，要自己改。

## 已知限制

* Root 模式靠輪詢：閒置時每 20 ms 一次、每次約 0.55 ms CPU（讀 1 byte）；一點觸控時
  每次約 2 ms（估計，未實測）。輪詢執行緒是 `LOW_REALTIME_PRIORITY`，用高解析度計時器。
* Root 模式的 RP1 BAR 位址是登錄檔設定；韌體若把 RP1 放在別處，要改
  `Rp1Bar1High/Low`（`CHIP_ID` 對不上時驅動拒絕執行）。
* 模擬 I2C 沒有多主控仲裁；TypixDeck 上 ESP32 只有在 `MUX_SEL` = 1 時才碰得到觸控 I2C。
