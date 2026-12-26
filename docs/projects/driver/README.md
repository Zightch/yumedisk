# 驱动与 AppKernel

这里放 `YumeDiskKMDF`、`YumeDiskSCSI` 和 `AppKernel` 的实现规则与组件入口。协议结构、命令和 I/O 生命周期以 [`docs/protocols/driver-app/`](../../protocols/driver-app/README.md) 为准。

驱动的设计模型（三个平面、按盘控制路径、独立模块、资源、等待、身份与状态）见 **[model.md](./model.md)**；下面的规则都是这份模型的落地约束。

## 索引

- [KMDF README](../../../windows/YumeDiskKMDF/README.md)
- [SCSI README](../../../windows/YumeDiskSCSI/README.md)
- [AppKernel SDK](../../../windows/AppKernel/AppKernel-SDK文档.md)
- [AppKernel 设计](../../../windows/AppKernel/AppKernel设计文档.md)
- [生命周期保证与设计取舍](./lifecycle-guarantees.md)
- [内核组件测试范围](./testing.md)

## 长期实现规则

1. `KMDF` 只做会话/盘行、子设备总线、watchdog 和 direct-I/O transport，不做自己的
   数据面状态机。
2. `SCSI` 每块盘一个子适配器、一个单元，只有该单元自己的读/写队列；不同盘不共享
   数据面锁或队列。
3. `App` 只按盘并发，不共享全局数据面 worker 池。
4. `WRITE_BATCH` 携带的 ack 是唯一写 ACK 入口；独立 `WRITE_ACK_BATCH` 已删除（命令号 23 保留为空洞）。
   写批的批级状态只表示命令是否被受理：未受理返回失败且一项都不生效，驱动侧受理后
   一律 `STATUS_SUCCESS`。逐项结果分别看槽（`FilledCount`）、写事件终态（`Closed[]`，成功与
   失败都交）和 ack 2 bit 码（`AckStatus`，只用于发现协议违规）。staging 只按
   `Closed[].Status` 收口，不按 ack 码；安全弹出等 close 队列清空，不依赖宿主补 ack。
5. 热路径 print 只用于短期定位，定位完成后删除，否则性能数据不可信。
6. 锁内只做状态转移，copy、complete、free、wait、`IoCallDriver` 都放到锁外。
7. 热路径不做 per-slot alloc/free IRP/work item，优先用 session-owned 对象池和长期 worker。
8. 宿主指针里只有批头的 `KernelVa` / `Capacity` 由 KMDF proxy 填；ack 的 `PayloadVa` /
   `SourceVa` / `MediaVa` 由应用自己填，结算时已经可用。驱动不校验这些字段：不做
   `ProbeFor*`，也不按指针值判断地址空间；拷贝一律在 `__try` 内完成，失效地址按
   `STATUS_INVALID_USER_BUFFER` 返回。契约见
   [ACK 中的宿主指针](../../protocols/driver-app/io-lifecycle.md#ack-中的宿主指针)。
9. 关闭路径不做超时兜底，**所有构建一致**：等到 owner 结清，失败表现为硬挂，不保留
   请求、缓冲或句柄；驱动不提供 debug-only 断言。契约见
   [关闭承诺、安全不变式与审计基线](../../protocols/driver-app/close-invariants.md) 的 `I1`-`I10`。
10. 建盘/删盘不是全局队列作业：每个控制事务在自己调用线程上做会话准入和盘行阶段转移，
    同一 `DiskHandle` 的并发由盘行阶段（`Starting` / `Configuring` / `Ready` /
    `Removing`）认领。控制操作不受全局队列影响，但受理按每盘/每单元状态决定：
    `RemoveDisk` 在盘行 `Starting`、`Configuring`（建盘事务进行中）、`Removing` 或冷拔中
    返回 `STATUS_DEVICE_BUSY`，行不存在返回
    `STATUS_NOT_FOUND`；会话 `Closing` / `Closed` 返回 `STATUS_DELETE_PENDING`，会话
    `Broken` 返回 `STATUS_DEVICE_NOT_READY`，其余直接受理；删全部逐盘处理，被其他事务
    持有的盘留给该事务；
    安全弹出只有单元 `Ready` 且无 `EjectPending` 才进入流程，`Terminated` 直接成功，
    `Creating` / `Preparing` / `Removing` 或已有弹出返回 `SRB_STATUS_BUSY`。SCSI 侧
    Configure/Remove 由每 adapter 的生命周期互斥串行化；flush 和弹出排进该子
    适配器唯一的 PASSIVE flush worker。没有控制器作业队列，也没有控制器线程。契约见
    [生命周期保证](./lifecycle-guarantees.md)。
11. 控制命令不设驱动自造的超时：所有 KMDF → SCSI 控制命令都直连子适配器启动上报里交出
    的 `SubmitRoutine`，在调用线程上同步执行，不经过 StorPort；flush/弹出交给 flush
    worker 后完成 SRB。`HwStartIo` 的 PnP 分支由 StorPort 在 PASSIVE 交付。
12. 读写 SRB 允许无限：它等的是宿主媒体，属于跨不可控边界；活性靠心跳，回收靠
    关闭会话。驱动不发明时间。
13. GUID/UUID 的取用顺序固定：先看系统是否已经定义过（WDK/SDK 头里的
    `GUID_DEVINTERFACE_*`、`DEVPKEY_*`、设备属性键等），**有就直接用系统的符号**，
    系统定义的优先级高于自己写；系统没有定义才按项目自定义处理，且只写在公共头文件
    `windows/shared/yumedisk_proto.h`，一个 GUID 只定义一次。任何 `.c`/`.h` 都不手写
    GUID 字面量，也不复制系统 GUID 的值。
14. 子适配器的启动结果由它自己反向上报：miniport 在 `HwInitialize` 末尾向总线发一次
    `IOCTL_YUMEDISK_ADAPTER_STATE`（成功带 storport FDO/PDO、`UnitState=Creating` 与控制
    端点，失败带 NTSTATUS），KMDF 校验版本和端点形状后把盘行标成 `Configuring` 并记
    FDO，但不结算建盘；建盘线程确认盘行持有端点后继续 ConfigureUnit，完成 CreateDisk
    响应后再等 SCSI 的 `PrepareReady`，成功才发布
    `Ready` 并发总线变化。KMDF 不枚举 storport 接口、不轮询启动、不读任何 devnode 状态。
    PDO 创建之后到子适配器上报之前的窗口，KMDF 不做承诺：没有上报就一直等；驱动镜像、
    加载、签名、重启等属于外部因素，KMDF 不处理（见 lifecycle §1.1）。
15. 磁盘对象的友好名称是应用输入：`CreateDisk.FriendlyName` 存在盘行里，KMDF 在
    `GUID_DEVINTERFACE_DISK` 接口到达时写到磁盘 PDO 的 `DEVPKEY_Device_FriendlyName`；
    接口和盘行的匹配用磁盘 PDO 的 `DEVPKEY_Device_Parent` 与该盘当前引用的子适配器 PDO 的完整实例 ID 比较。
    名字应用是异步尽力而为，不参与建盘事务；没名字才回退到系统 vendor/product。
16. 按盘的线协议标识是 AppKernel 分配的盘句柄：`YUMEDISK_HEADER.DiskHandle` 是 32 位
    不透明 token，`CREATE_DISK` 不再携带 target；建盘、删盘、读写批、cancel、事件和
    槽记录都用它。`AK_DISK_PARAMS.ClientToken` 只在 AppKernel 的应答/诊断里原样带回，
    不进入驱动线协议；应用层的 target id 只是客户端自己的 token。事件通道是会话级的，
    驱动侧没有 per-target 事件槽；`DeviceRemoved` 与 `StopRequest` 都由 KMDF 交付（后者由
    SCSI 经 `StopRoutine` 反向回调触发），两者共用同一条会话事件通道，记录自带 `DiskHandle`。

17. 组件版本只有一个来源 `YUMEDISK_COMPONENT_VERSION_BE`，校验分两处：`AkOpen`
    只比对 KMDF；SCSI 是子设备，没有子设备时版本未知，不提供查询、不缓存。每块盘在
    子适配器启动上报时校验 SCSI 版本，不匹配就让本次建盘以
    `STATUS_REVISION_MISMATCH` 失败，应用展示为“scsi版本不匹配”。对外展示只有
    客户端版本、AppKernel、驱动（KMDF）三项，不拆分 SCSI。`QueryKmdfInfo` 同时返回
    KMDF 支持的最大盘数 `MaxDisks`，运行时的最大盘数只从该响应读取。

18. 建盘/删盘的失败原因放在线协议头 `YUMEDISK_HEADER.Status`，IOCTL 以成功完成；
    唯一让 IOCTL 失败的情形是输出缓冲不足（包括 `QueryKmdfInfo` 输出缓冲小于驱动响应长度）。
    直接把 NTSTATUS 作为 IOCTL 失败返回会被
    Win32 边界压成 `ERROR_GEN_FAILURE`，上层只能看到 `0xC0000001`（例如 SCSI 版本
    不匹配就丢失了 `STATUS_REVISION_MISMATCH`）。`QueryKmdfInfo` / `Heartbeat` 的会话
    准入失败仍直接以 IOCTL 状态完成。

## 停机与拆盘边界

AppKernel 拆除磁盘时，会先关闭宿主回调闸门，再等待已经进入宿主回调（`read_bytes` / `read_source` / `release_read_sources` / `on_event`）的线程返回。这个等待是无期限的：

- **拆盘 / 停机等待宿主回调排空是无期限的。** 慢读会完成；不允许用超时把仍在执行的回调当成泄漏对象。回调可能还要访问 `disk_ctx` 和 runtime，提前返回只会让宿主在释放 runtime 后发生 UAF，所以宁可把停机等到它返回。
- 闸门关闭后，迟到的 I/O 完成不会再调用宿主（完成路径先看 stop 标志）；在途回调返回后，剩下的 worker 会走到退出点。
- 资源回收依赖“关闭会话”而不是单笔读超时：会话关闭会让在途 I/O 失败并返回，从而让回调自己走完。
- 数据面读写不做超时，链路活性由心跳 / 保活证明；完整语义见 [rust-cli 网络实现的数据面超时边界](../rust-cli/network.md#数据面超时边界)。

## 排查与验证

- 历史问题现象和实测结果见 [Windows 驱动问题排查笔记](../../tmp/archive/2026-12-03-windows-driver-troubleshooting/Windows驱动问题排查笔记.md)。
- 驱动构建、签名与打包步骤见各组件 README 和 [setup README](../../../windows/setup/README.md)。
