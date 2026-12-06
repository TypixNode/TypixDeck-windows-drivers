# uefi: optional firmware patch for the GT911 ACPI mode

[繁體中文](#繁體中文)

Licence: BSD-2-Clause-Patent ([LICENSE](LICENSE)), the licence of EDK2 /
edk2-platforms, whose file this patch modifies. Upstream notices in the
patched file are unchanged.

| File | What it is |
|---|---|
| [`edk2-platforms-typixdeck-gt911-acpi.patch`](edk2-platforms-typixdeck-gt911-acpi.patch) | **Optional, board-specific, untested on hardware.** Changes only `Platform/RaspberryPi/RPi5/AcpiTables/Rp1Peripherals.asi` of the `edk2-platforms` tree used by [rpi5-uefi](https://github.com/damian5466/rpi5-uefi) (written against rpi5-uefi `21c5034`, edk2-platforms `313a8915`). |

**You do not need it for touch to work.** The driver in
[`../touch-gt911`](../touch-gt911/README.md) works without any firmware change
in its root-enumerated mode (`Root\TypixDeckGt911`: bit-banged I2C on RP1
GPIO10/11, polling). That mode is the one verified on the device.

What the patch enables:

* I2C1's `PinFunction` moves from GPIO2/3 (header pins 3/5, which carry DPI
  video on TypixDeck) to GPIO10/11 (RP1 alt3 = I2C1, where the GT911 is wired);
* a new ACPI device `\_SB.RP1B.TPD0` with `_HID` `TPDK0911`,
  `I2cSerialBusV2(0x5D, 400 kHz, \_SB.RP1B.I2C1)` and
  `GpioInt(Edge, ActiveLow, \_SB.RP1B.GPI0){27}`.

With it, Windows enumerates `ACPI\TPDK0911` and the same driver uses the
proper stack: SPB (SpbCx through the RP1 I2C driver) for the bus and the GPIO
interrupt on GPIO27 instead of polling. This path has only been compiled,
never run. Before booting such a firmware, remove the root-enumerated device
(`touch-gt911\tools\install.ps1 -Uninstall`), or both modes will drive
GPIO10/11. Do not use the patch on boards where header pins 3/5 must stay
I2C1.

Apply on top of the other rpi5-uefi patches you use (it touches only the ACPI
file):

```sh
cd edk2-platforms
patch -p1 < /path/to/edk2-platforms-typixdeck-gt911-acpi.patch
```

The build scripts and the CM5 Wi-Fi firmware patch live in the generic
collection, [rpi-windows-arm64-drivers `uefi/`](https://github.com/TypixNode/rpi-windows-arm64-drivers/tree/main/uefi).

## 繁體中文

授權：BSD-2-Clause-Patent（[LICENSE](LICENSE)），與被修改的 EDK2／edk2-platforms 相同；
被修改檔案裡的上游聲明不變。

[`edk2-platforms-typixdeck-gt911-acpi.patch`](edk2-platforms-typixdeck-gt911-acpi.patch)
是**選用、板子專用、尚未在實機測試**的修補，只改 rpi5-uefi 使用的 `edk2-platforms`
裡的 `AcpiTables/Rp1Peripherals.asi`（對應 rpi5-uefi `21c5034`、edk2-platforms `313a8915`）。

**觸控不需要它。** [`../touch-gt911`](../touch-gt911/README.zh-TW.md) 的 root 列舉模式
（`Root\TypixDeckGt911`，在 RP1 GPIO10/11 上模擬 I2C、輪詢）不必改韌體，也是實機驗證過的模式。

它啟用的東西：把 I2C1 的 `PinFunction` 從 GPIO2/3（TypixDeck 上是 DPI 影像訊號）改到
GPIO10/11，並新增 ACPI 裝置 `\_SB.RP1B.TPD0`（`TPDK0911`，I2C1 上 0x5D、400 kHz，
GPIO27 邊緣觸發 GpioInt）。Windows 會列舉出 `ACPI\TPDK0911`，同一個驅動改走 SPB＋GPIO
中斷，不再輪詢。這條路徑**只編譯過、從沒跑過**。開這種韌體前先移除 root 列舉裝置
（`touch-gt911\tools\install.ps1 -Uninstall`），否則兩種模式會同時驅動 GPIO10/11。
