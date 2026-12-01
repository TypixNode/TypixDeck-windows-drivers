# Building

[繁體中文](#繁體中文)

The drivers here are built from the command line with MSVC and the WDK (`cl`,
`link`, `rc`, `Inf2Cat`); no Visual Studio project or WDK VSIX is needed.

## Requirements

| Component | Version used |
|---|---|
| Windows 10/11, x64 or ARM64 (the reference build machine is a Windows 11 ARM64 VM) | - |
| Visual Studio 2022 (Community is fine) with **MSVC v143 ARM64 build tools** (`Microsoft.VisualStudio.Component.VC.Tools.ARM64`) | 17.14, MSVC 14.44 |
| Windows SDK | 10.0.26100.0 |
| **Windows Driver Kit** | 10.0.26100 (files install under `10.0.26100.0`) |
| Windows PowerShell | 5.1 (inbox) |

The WDK is available from Microsoft
(<https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk>) or
`winget install Microsoft.WindowsWDK.10.0.26100`.

## Build

From the repository root:

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
```

* `-Output <dir>` is **required** (under Windows PowerShell 5.1 `$PSScriptRoot`
  is empty inside `param()` defaults). The script finds its sources relative to
  its own directory.
* Warnings are errors (`/W4 /WX`). `-Analyze` adds `/analyze` (without `/WX`).
* The package lands in `<Output>\gt911touch\` (`.sys`, `.inf`, `.cat`, `.pdb`);
  the script prints each file's size and the PE machine of the `.sys`
  (`0xAA64` = ARM64).
* `vcvarsall.bat amd64_arm64` (the x64 cross compiler) is used; on an ARM64
  host it runs under x64 emulation. A build takes seconds.
* The package is unsigned unless `-CertificateThumbprint <SHA1>` is given
  (certificate in `CurrentUser\My` of the build machine, see
  [`tools/new_test_cert.ps1`](../tools/new_test_cert.ps1) `-KeyStore CurrentUser`).
  Usually you sign on the target instead, see [INSTALL.md](INSTALL.md).

## 繁體中文

在裝有 VS 2022（含 MSVC v143 ARM64 建置工具）、Windows SDK 與 WDK 10.0.26100 的
Windows（x64 或 ARM64）上，於存放庫根目錄執行：

```bat
powershell -NoProfile -ExecutionPolicy Bypass -File touch-gt911\build.ps1 -Output C:\build\touch-gt911
```

`-Output` 必填；警告視為錯誤（`/W4 /WX`）；輸出在 `<Output>\gt911touch\`。預設不簽章，
通常在目標機上用安裝腳本簽，見 [INSTALL.md](INSTALL.md)。
