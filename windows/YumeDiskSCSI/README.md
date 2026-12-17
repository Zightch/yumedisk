# YumeDiskSCSI

Storport 虚拟磁盘驱动（miniport）。

## 组件职责

- 每个单元的队列、系统 SRB 和 ACK 判定。数据入站响应同时受 CDB 分配长度和 SRB 缓冲区限制，
  回填实际字节数。读写批只报告等待分配槽的作业。带 DIRECT 读 ACK 的批在消费后可空批完成。
- 槽写首错即停止派发新分片。成功与失败都等已发分片逐一结算并排空锁外拷贝，再发布 `Closed`。
  拆除先摘链，仍等锁外拷贝结束，未结算的事件随盘清理，不依赖宿主继续 ACK。
- 单元状态机 `Creating -> Preparing -> Ready -> Removing -> Terminated`：`ConfigureUnit`
  只进入 `Preparing`，HwInitialize 创建的常驻 Prepare worker 送达 `PrepareReady` 成功后
  才 `Ready` 并发总线变化。永久拆除适配器时 `YdPrepareStop` 置 `PrepareStop`、唤醒 worker
  并等 `PrepareExited`；worker 看到停止后不再访问单元。握手发送失败时，取走挂起的
  Watch 并在锁外完成。若 Watch 稍后才到，返回相同的准备失败状态，供 KMDF 回滚并报告给 AK。
- 协议 `0.1.2.2`。`ScsiStopAdapter` 与 `ScsiRestartAdapter` 仅原子更新电源代次。
  暂停期间新 SCSI 和刷新请求返回 BUSY，管理请求仍可执行。弹出作业在入队保存代次，
  排水、向 KMDF 请求裁决和提交结果时核对，跨暂停的旧作业不能再移除介质。
  PnP 移除和资源释放仍走永久拆除路径。
- 页路径：section pageable 视图 + 每个页路径单元一个 PASSIVE page worker（`ConfigureUnit`
  选定 Page 时创建），每笔请求重新建 MDL 并锁页；不预锁定整盘、不按磁盘容量设上限，
  配置失败不回落槽路径。槽路径单元不建 page worker。
- 系统弹出时分配 attempt，排空写与终态交付，在锁外调用 KMDF 等待决定。单元只管理自己的弹出作业。
  SRB 给出超时时，从入队开始计时并预留 250 毫秒完成请求。排水最多 5 秒，KMDF 等待宿主最多 3 秒。
  两段等待共用清醒时间基准，睡眠不重置预算。永久拆除使用 `AbortEvent` 唤醒等待者。
  `START STOP UNIT(IMMED=1, LoEj=1)` 直接回 ILLEGAL REQUEST。
- 不持有 session 控制面；控制会话和 miniport 代理由 `YumeDiskKMDF` 承担。
- `MODE SENSE(0x08)` 始终报告 `WCE = 0`。`MODE SELECT` 对缓存页的 WCE 请求只做格式校验，
  返回成功且不改变缓存状态：设备管理器调整移除策略时会带 `WCE = 1` 下发，拒绝会让
  策略页退化为“需要重启电脑”。
- INQUIRY 的 8 字节 `VendorId` 与 16 字节 `ProductId` 生成磁盘 PnP 硬件 ID
  `SCSI\DiskZightch_YumeDisk________`（空格转为下划线）。该 ID 同时用于
  `YumeDiskDisk.inf` 默认移除策略包和卸载清理，改 INQUIRY 字段时必须同步。

## 本地开发构建

需要 Visual Studio 2026 和 WDK 10.0.28000.0。

```text
msbuild windows\YumeDiskSCSI\YumeDiskSCSI.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 "/p:ApiValidator_ApiExtractorExePath=C:\Windows Kits\10\bin\10.0.28000.0\x64"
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
