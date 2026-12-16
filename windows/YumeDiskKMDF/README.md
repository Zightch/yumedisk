# YumeDiskKMDF

KMDF 控制/会话驱动。

## 组件职责

- 应用准入：`Creating → Idle → Opening → Active → Closing → Idle`。设备及子列表创建、
  磁盘通知注册完成后才允许打开。硬件释放先关闭准入；重新准备不会覆盖仍在使用的会话。
  内核子适配器上报独立于应用准入。
- 仅 `Idle` 可预约，打开失败归还预约。`Opening/Active` 返回 `STATUS_SHARING_VIOLATION`；
  初始化、硬件未就绪及 `Closing` 返回 `STATUS_DEVICE_BUSY`。打开回调不等待 PnP。
- heartbeat、watchdog 和 direct-I/O transport。
- miniport 代理，以及 `AppKernel` 与 `YumeDiskSCSI` 之间的 slot/事件传输。
- 盘行按 `Free → Starting → Configuring → Ready → Removing → Free` 推进。子适配器上报后
  配置单元、安装 Watch、提交 `PrepareReady`，之后才回复建盘成功。配置中 Watch 提前结束会
  唤醒建盘者回滚；握手发送失败时沿原建盘响应返回 SCSI 的失败状态。SCSI 单独维护弹出尝试，拒绝或超时不改变盘行，终止由 Watch 或 PDO 清理确认。
- 不实现 target 队列和系统 SRB 判定；这些由 `YumeDiskSCSI` 承担。

## 拆盘和重开

- 最后句柄清理、显式 CLOSE 和 watchdog 共用关闭选主，设备锁先于会话锁。最后句柄清理
  保活文件对象并交给工作项；显式 CLOSE 同步排空宿主资源。设备独立统计子 PDO，从创建前
  预约到失败或清理回调归还，覆盖普通拆盘后已复用的盘行。只有会话排空且计数为零才允许重开。

- 建盘提交在会话锁内同时认领 `PrepareReady`、发布盘行并匹配缓存事件，锁外完成请求。
  普通批量移除先检查所有行，存在尚未发布或正被其他事务拆除的行时整批返回忙。
  关闭则先阻止准入，唤醒建盘事务，等控制事务结束后接管剩余行。
- `SubmitRefs` 覆盖端点调用，`SlotRefs` 覆盖到槽真正归还。先排空提交，再停单元、
  撤端点、释放 FDO 引用并报告子设备缺失。SCSI 必须对每个挂起的 token 回调一次。
  取消与完成交错时，最后持有者完成 WDF 请求后才归还槽，清扫方不能代替它释放输出映射。
- 总线为子设备分配跨会话递增的代次。迟到的清理回调在会话锁内同时核对盘号、代次和
  子设备对象，锁外不再访问盘行。正常拆除排空槽后即可释放行；无法确认停盘或解绑且 PDO
  仍在时保留清理等待。系统设备列表随后才可能收敛，控制会话重开不代表新盘已可访问。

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
