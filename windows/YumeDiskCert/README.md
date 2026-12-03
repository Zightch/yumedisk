# YumeDisk 驱动证书（开发 / 安装信任根）

## 最终约定

安装包采用这条固定链路：

1. **用 Windows 证书库私钥生成自签名代码签名证书**（`New-SelfSignedCertificate` → `CurrentUser\My`）
2. **只导出公钥** `driver/YumeDiskDriver.cer`（**不**导出 `.key` 文件）
3. 驱动 `.sys` 使用**已获系统信任的第三方/代签结果**（放在 `windows/setup/sys/`）
4. 组装包时对最终 `.sys` 跑 **Inf2Cat** 生成 `.cat`
5. 用证书库中的同一把私钥 **只签 `.cat`**（不要用这把测试证去覆盖重签已代签的 `.sys`）
6. 安装时把包根 `YumeDiskDriver.cer` 写入 `LocalMachine\Root` + `TrustedPublisher`，再入库/绑定驱动

本地日常编译 SCSI/KMDF 仍可通过 `windows/shared/YumeDriverSelfSign.*` 用同一证书给构建产物签名，便于开发机自测；**发行打包以 `windows/setup/build.ps1` 为准**。

驱动组件 README 不再重复证书、Inf2Cat 和打包步骤，只保留组件差异并链接到这里与
[`../setup/README.md`](../setup/README.md)。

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
顺序永远是：**最终 sys 定稿 → Inf2Cat → 再签 cat**。

## Windows Driver Policy（2026-04 起）

自签名 `.cat` + `Root` / `TrustedPublisher` 只解决“证书是否受信任”，不解决“系统是否还允许
旧信任链”。2026-04 更新把 WHCP 驱动策略推到强制模式后，未经 WHQL / attestation 签名
（包括 2015 年已废弃的 cross-signing 交叉签名）的驱动会在**加载**时被拦：设备管理器
Code 39、内核状态 `0xC000026C`、代码完整性事件 3077，而安装阶段本身是成功的。

- 开发机 / 测试机临时恢复：`windows/shared/Remove-WindowsDriverPolicy.ps1`（默认演练，
  `-Verify` 看状态，`-Apply` 备份并删除，重启生效）；同目录 `一键解除驱动安装限制.bat`
  是自提权菜单入口。
- 发行不能依赖这个脚本：对外分发仍要走 Partner Center 的 attestation 或 WHQL 签名，
  否则用户机器跨过策略评估期后同样被拦截；Windows 功能更新也可能重新下发策略。
- 完整现象、事件字段、策略 ID 和回滚步骤见
  [驱动内核组件测试范围 §驱动加载被 Code 39 拦截](../../docs/projects/driver/testing.md#驱动加载被-code-39-拦截)。
