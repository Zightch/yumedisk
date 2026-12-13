# YumeDiskKMDF

KMDF 控制/会话驱动。

## 组件职责

- 打开、维护和关闭 `AppKernel` 控制会话。
- heartbeat、watchdog 和 direct-I/O transport。
- miniport 代理，以及 `AppKernel` 与 `YumeDiskSCSI` 之间的 slot/事件传输。
- 建盘两段握手：子适配器首次上报只把盘行标成 `Configuring`；建盘线程完成 `CreateDisk`
  响应后挂起并完成 SCSI 的 `PrepareReady`，成功才发布 `Ready`。同一 `DiskHandle` 在
  Create 响应已发出、`PrepareReady` 未完成时，`RemoveDisk` 返回 `STATUS_DEVICE_BUSY`；
  行不存在返回 `STATUS_NOT_FOUND`。
- 不实现 target 队列和系统 SRB 判定；这些由 `YumeDiskSCSI` 承担。

## 本地开发构建

需要 Visual Studio 2026 和 WDK 10.0.28000.0。

```text
msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false
```

构建后的开发机自签只用于本机自测；签名材料与证书路径见
[`../YumeDiskCert/README.md`](../YumeDiskCert/README.md)。

## 发行签名与打包

自签、Inf2Cat、`.cat` 签名和安装包组装的共用步骤不在这里重复：

- 证书生成、Inf2Cat 顺序和信任链要求：见
  [`../YumeDiskCert/README.md`](../YumeDiskCert/README.md)。
- 替换已签 `.sys`、组装 package-root、安装包流程：见
  [`../setup/README.md`](../setup/README.md)。

本组件只需要把 Release 包骨架交给 `windows/setup/build.ps1`，不要再用开发自签证覆盖
发行用的 `YumeDiskKMDF.sys`。
