# YumeDisk 驱动证书（开发 / 安装信任根）

## 最终口径

正式安装包采用这条固定链路：

1. **用 Windows 证书库私钥生成自签名代码签名证书**（`New-SelfSignedCertificate` → `CurrentUser\My`）
2. **只导出公钥** `driver/YumeDiskDriver.cer`（**不**导出 `.key` 文件）
3. 驱动 `.sys` 使用**已获系统信任的第三方/代签结果**（放在 `windows/setup/sys/`）
4. 组装包时对最终 `.sys` 跑 **Inf2Cat** 生成 `.cat`
5. 用证书库中的同一把私钥 **只签 `.cat`**（不要用这把测试证去覆盖重签已代签的 `.sys`）
6. 安装时把包根 `YumeDiskDriver.cer` 写入 `LocalMachine\Root` + `TrustedPublisher`，再入库/绑定驱动

本地日常编译 SCSI/KMDF 仍可通过 `windows/shared/YumeDriverSelfSign.*` 用同一证书给构建产物签名，便于开发机自测；**发行打包以 `windows/setup/build.ps1` 为准**。

## 生成

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File windows\YumeDiskCert\driver\New-YumeDiskDriverCert.ps1
```

- 默认复用 `CurrentUser\My` 中已有的 `CN=YumeDisk Driver Certificate`
- `-Force` 删除旧证并重建
- 输出：`windows/YumeDiskCert/driver/YumeDiskDriver.cer`
- 私钥始终留在系统证书库

`.cer` / `.key` / `.pfx` 等材料已被 gitignore；仓库只保留生成脚本。

## 为什么必须 Inf2Cat

`.cat` 里登记的是文件哈希。只替换 `.sys`、沿用旧 `.cat` 再签名，Windows 会在 `SetupCopyOEMInf` 阶段失败（目录清单与文件不一致）。  
正确顺序永远是：**最终 sys 定稿 → Inf2Cat → 再签 cat**。
