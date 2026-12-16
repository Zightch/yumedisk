# YumeDiskSCSI

Storport 虚拟磁盘驱动（miniport）。

## 组件职责

- 每个单元的队列、系统 SRB 和 ACK 判定。
- 单元状态机 `Creating -> Preparing -> Ready -> Removing -> Terminated`：`ConfigureUnit`
  只进入 `Preparing`，HwInitialize 创建的常驻 Prepare worker 送达 `PrepareReady` 成功后
  才 `Ready` 并发总线变化。适配器停止时 `YdPrepareStop` 置 `PrepareStop`、唤醒 worker
  并等 `PrepareExited`；worker 看到停止后不再访问单元。握手发送失败时，取走挂起的
  Watch 并在锁外完成。若 Watch 稍后才到，返回相同的准备失败状态，供 KMDF 回滚并报告给 AK。
- 系统取消的最终判定。
- 页路径：section pageable 视图 + 每个页路径单元一个 PASSIVE page worker（`ConfigureUnit`
  选定 Page 时创建），每笔请求重新建 MDL 并锁页；不预锁定整盘、不按磁盘容量设上限，
  配置失败不回落槽路径。槽路径单元不建 page worker。
- 系统弹出时的在途写排空、`StopRequest` attempt 分配和 `StopResponse` 校验；
  `START STOP UNIT(IMMED=1, LoEj=1)` 直接回 ILLEGAL REQUEST。
- 不持有 session 控制面；控制会话和 miniport 代理由 `YumeDiskKMDF` 承担。

## 本地开发构建

需要 Visual Studio 2026 和 WDK 10.0.28000.0。

```text
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 /p:ApiValidator_Enable=false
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
发行用的 `YumeDiskSCSI.sys`。
