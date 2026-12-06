# TypixDeck-windows-drivers

[English](README.md)

**TypixDeck** 掌機專用的 Windows 11 ARM64 驅動。TypixDeck 是 Raspberry Pi Compute
Module 5 載板，搭配 3.2 吋 1024x768 RGB DPI 螢幕與 Goodix GT911 電容觸控晶片。

> **非官方、實驗性。** 這不是 Raspberry Pi、Microsoft 或 Goodix 的官方軟體，與它們沒有
> 關係，也未經背書。這裡的東西都是**測試簽章的核心程式碼**，需要開啟測試簽章並關閉
> Secure Boot。請只在可以重灌的裝置上使用。

## 硬體

| | |
|---|---|
| 運算模組 | Raspberry Pi CM5（測試機：CM5 Lite，BCM2712 D0） |
| 螢幕 | 3.2 吋 1024x768 RGB DPI，接 RP1 GPIO（DPI） |
| 觸控 | Goodix GT911，RP1 GPIO10（SDA）／GPIO11（SCL），INT 接 GPIO27；reset 由板上的 ESP32-S3 協處理器控制 |
| 電池 | ST STC3117 電量計（0x70），RP1 GPIO38（SDA）／GPIO39（SCL）= 模組 SDA0/SCL0，經 CM5／ESP32 I2C 多工器 |
| 韌體 | [rpi5-uefi](https://github.com/damian5466/rpi5-uefi)（ACPI 模式）與它的 RP1 GPIO／I2C 驅動 |

## 狀態

| 功能 | 目錄 | 狀態 | 授權 |
|---|---|---|---|
| 觸控：GT911 呈現為 HID 觸控螢幕（VHF） | [`touch-gt911`](touch-gt911/README.zh-TW.md) | root 列舉輪詢模式**可用**：Windows 出現 5 點「HID-compliant touch screen」，實機用手指點選、登入、正常操作桌面。**未測**：2–5 點同時觸控、ACPI／SPB 模式、中斷驅動回報、睡眠／喚醒 | MIT |
| 觸控：SPB／中斷模式用的 ACPI 節點 | [`uefi`](uefi/README.md) | 選用的韌體修補，**尚未在實機測試** | BSD-2-Clause-Patent |
| 電池：STC3117 電量計呈現為 Windows 系統電池 | [`battery-stc3117`](battery-stc3117/README.zh-TW.md) | 實機充電中**可用**：晶片 SOC、充電／接電狀態、Windows 電池 API 一致，16 分鐘無 I2C 錯誤。**未測**：工作列圖示（沒人看螢幕）、拔電放電路徑、睡眠喚醒 | MIT |
| 顯示：內建 DPI 螢幕 | - | Windows 下螢幕是靠 RP1 DPI 的 UEFI GOP 修補點亮的（韌體 framebuffer，沒有 Windows 顯示驅動）；這個修補**還沒在這裡公開** | - |

設定與診斷見驅動的 README。

## 和 rpi-windows-arm64-drivers 的關係

[rpi-windows-arm64-drivers](https://github.com/TypixNode/rpi-windows-arm64-drivers)
是給 Raspberry Pi 板子用的通用驅動集（Wi-Fi CYW43455、CM5 Wi-Fi 韌體修補、USB 等），
TypixDeck 也需要那些。本存放庫只放 TypixDeck 載板專屬的東西（腳位分配、螢幕、觸控晶片）。
觸控驅動最早在那個驅動集裡開發，之後搬到這裡。

## 快速開始

1. 在 TypixDeck 上用 rpi5-uefi 開 Windows 11 ARM64，開啟測試簽章（[docs/INSTALL.md](docs/INSTALL.md)）。
2. 在裝有 VS 2022（ARM64 工具）與 WDK 10.0.26100 的 Windows 上編譯（[docs/BUILD.md](docs/BUILD.md)）：

   ```bat
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
   ```

3. 在裝置上以系統管理員執行：

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File tools\new_test_cert.ps1
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\install.ps1 -Dir C:\build\touch-gt911\gt911touch
   powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\tools\status.ps1
   ```

## 目錄

| 路徑 | 內容 |
|---|---|
| [`touch-gt911/`](touch-gt911/README.zh-TW.md) | GT911 觸控驅動：`src/`、`inf/`、`build.ps1`、`tools/install.ps1`、`tools/status.ps1` |
| [`battery-stc3117/`](battery-stc3117/README.zh-TW.md) | STC3117 電池驅動（電池類別 miniport）：`src/`、`inf/`、`build.ps1`、`tools/install.ps1`、`tools/uninstall.ps1`、`tools/status.ps1` |
| [`uefi/`](uefi/README.md) | 觸控晶片用的選用 edk2-platforms ACPI 修補 |
| [`tools/`](tools/new_test_cert.ps1) | `new_test_cert.ps1`：測試簽章憑證 |
| [`docs/`](docs/BUILD.md) | [BUILD.md](docs/BUILD.md)、[INSTALL.md](docs/INSTALL.md) |

## 授權

MIT（[LICENSE](LICENSE)），[`uefi/`](uefi/LICENSE) 除外：與它修改的 EDK2 程式碼相同，採 BSD-2-Clause-Patent。
