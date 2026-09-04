# YumeDisk Windows 安装包

本目录用 Inno Setup 打出正式安装程序，并复用 `driver-setup-core` / `setup-helper` 完成证书与驱动安装、协议注册、预清理与失败回滚。

证书与驱动签名的完整口径见 [`../YumeDiskCert/README.md`](../YumeDiskCert/README.md)。

## 发行驱动包固定流程

```text
系统证书库生成自签码签证书
        │
        ▼
导出 YumeDiskDriver.cer（私钥留在 CurrentUser\My）
        │
        ▼
放入已信任签名的 YumeDiskSCSI.sys / YumeDiskKMDF.sys 到 setup/sys/
        │
        ▼
build.ps1：Release INF 骨架 + 覆盖 sys
        │
        ▼
Inf2Cat 生成与当前文件一致的 .cat
        │
        ▼
用证书库私钥签名 .cat（不重签已代签的 .sys）
        │
        ▼
output/drivers/ 作为 package-root（含根目录 cer）
```

要点：

- **不要**只换 `.sys` 却沿用旧 `.cat`
- **不要**用测试自签证覆盖第三方已签好的 `.sys`
- 安装时先信任包根 `.cer`，再 `SetupCopyOEMInf` / 绑定设备

## 产物

```text
output/
  drivers/                  # 可直接给 devtidy 用的 package-root
    YumeDiskDriver.cer
    YumeDiskSCSI/
    YumeDiskKMDF/
  YumeDisk-Setup-<ver>.exe  # 安装包（需本机有 Inno Setup）
  setup-helper.exe
```

## 前置条件

1. 运行 `windows/YumeDiskCert/driver/New-YumeDiskDriverCert.ps1`，得到 `YumeDiskDriver.cer`，且私钥在 `CurrentUser\My`
2. Release|x64 构建过 `YumeDiskSCSI`、`YumeDiskKMDF`（至少提供 INF 包骨架）
3. 放入已签好的 `windows/setup/sys/YumeDiskSCSI.sys`、`YumeDiskKMDF.sys`
4. Release 构建 `tauri-client.exe`
5. 已安装 Windows Kits（`Inf2Cat.exe`、`signtool.exe`）
6. （打完整安装包时）Inno Setup 6；可选 WebView2 离线安装器放到 `vendor/`
7. 本地版本文件：复制 `version.example.txt` → `version.txt` 并改版本号（`version.txt` 已被 gitignore）

## 版本号

版本号只写在本地 `windows/setup/version.txt`（一行，例如 `alpha5.3`），**不要**改 `build.ps1` / `YumeDisk.iss` 来改版本。

```powershell
Copy-Item windows\setup\version.example.txt windows\setup\version.txt
# 编辑 version.txt
```

也可临时覆盖：`build.ps1 -Version alpha5.4`

产物文件名：`output/YumeDisk-Setup-<version>.exe`

## 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\setup\build.ps1
```

常用参数：

- `-SkipInno`：只组装并签名 `output/drivers`，不编译安装包
- `-SkipHelperBuild`：不重建 helper
- `-Version <ver>`：覆盖 `version.txt`

单独验证驱动包：

```powershell
devtidy install --package-root windows\setup\output\drivers
```

## 安装 / 卸载语义摘要

- 安装：预清理 →（可选）WebView2 → 释放文件 → 装证书/驱动 → 注册 `yumedisk://`（指向实际 `{app}\tauri-client.exe`）
- 失败：逆序回滚；不删除 `~/.yumedisk`；不卸载 WebView2
- 卸载：反注册协议 → 卸驱动/证书 → 删除程序目录；仍不碰 `~/.yumedisk`
