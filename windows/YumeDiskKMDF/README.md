# YumeDiskKMDF

KMDF 控制/会话驱动。

## 组件职责

- 应用准入：`Creating → Idle → Opening → Active → Closing → Idle`。设备及子列表创建、
  磁盘通知注册完成且进入 D0 后才允许打开。硬件释放先关闭准入；重新准备不会覆盖仍在使用的会话。
  内核子适配器上报独立于应用准入。
- 仅 `Idle` 可预约，打开失败归还预约。`Opening/Active` 返回 `STATUS_SHARING_VIOLATION`；
  初始化、硬件未就绪及 `Closing` 返回 `STATUS_DEVICE_BUSY`。打开回调不等待 PnP。
- 控制队列由软件管理电源。退出 D0 时暂停新会话和建盘，保留常驻批与事件槽的所有权。
  未发布的建盘由建盘者回滚，在锁外完成挂起的 `PrepareReady`。电源回调不等待宿主。
  系统睡眠或休眠时拒绝新弹出，保留已受理的 `StopRequest`。KMDF 按清醒时间复核原截止时间，
  恢复后只等剩余额度。关闭、硬件释放和 SCSI 中止仍会唤醒等待者。
- 心跳使用清醒时间。watchdog 每秒检查一次，在关闭选主的锁内复核 10 秒期限和暂停标记。
  返回 D0 只刷新活跃会话的心跳基准，不会重新打开已关闭的会话。
- miniport 代理，以及 `AppKernel` 与 `YumeDiskSCSI` 之间的 slot/事件传输。
- 盘行按 `Free → Starting → Configuring → Ready → Removing → Free` 推进。子适配器上报后
  配置单元、安装 Watch、提交 `PrepareReady`，之后才回复建盘成功。配置中 Watch 提前结束会
  唤醒建盘者回滚。启动上报与 `PrepareReady` 到达各有 30 秒等待上限。关闭会立即唤醒等待者。
- KMDF 校验容量和写槽对齐。弹出时，KMDF 通过配置时提供的入口接收 SCSI 作业，优先向 AK
  交付 `StopRequest`，校验当前 attempt、已交付状态和截止时间。作出决定或中止后自行摘除，
  无需 SCSI 再通知撤回。拒绝、失败和超时保留盘行。
- 不实现 target 队列和系统 SRB 判定；这些由 `YumeDiskSCSI` 承担。

## 拆盘和重开

- 最后句柄清理、`CloseSession`（协议 `0.1.2.3`，命令 8）和 watchdog 共用关闭选主，设备锁先于会话锁。最后句柄清理
  保活文件对象并交给工作项；显式关闭同步排空宿主资源。只有会话排空且所有 PDO 槽归还才允许重开。
- WDF 子项仍用 DiskId + Generation 识别。PnP 实例名按总线复用 Slot00–Slot15，创建前预约，
  失败或 PDO Cleanup 时归还；盘行回收不代表地址空闲。磁盘友好名称按父 PDO 完整实例 ID 匹配。
  系统可保留断开的实例；普通卸载按硬件 ID 清理这些记录。

- 建盘提交在会话锁内同时认领 `PrepareReady`、发布盘行，锁外完成请求。
  普通批量移除先检查所有行，存在尚未发布或正被其他事务拆除的行时整批返回忙。
  关闭则先阻止准入，唤醒建盘事务，等控制事务结束后接管剩余行。
- `SubmitRefs` 覆盖端点调用，`SlotRefs` 覆盖到槽真正归还。先排空提交，再停单元、
  撤端点、释放 FDO 引用并报告子设备缺失。SCSI 必须对每个挂起的 token 回调一次。
  取消与完成交错时，最后持有者完成 WDF 请求后才归还槽，清扫方不能代替它释放输出映射。
- 总线为子设备分配跨会话递增的代次。迟到的清理回调在会话锁内同时核对盘号、代次和
  子设备对象，锁外不再访问盘行。普通移除等待已创建的 PDO 清理。关闭开始时，
  仅在确认介质停止且端点解绑，或从未取得端点时，允许跳过 PDO 等待，包括正在等待的移除事务。
  无法确认时保留等待。所有路径都须等槽全部归还才释放行。
  系统设备列表随后才可能收敛，控制会话重开不代表新盘已可访问。

## 本地开发构建

需要 Visual Studio 2026 和 WDK 10.0.28000.0。

```text
msbuild windows\YumeDiskKMDF\YumeDiskKMDF.sln /t:Rebuild /p:Configuration=Release /p:Platform=x64 "/p:ApiValidator_ApiExtractorExePath=C:\Windows Kits\10\bin\10.0.28000.0\x64"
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
