# 体系与分工

## 定位

本文档定义驱动 / App 协议的总体分层、组件职责、设备发现方式、磁盘模型和版本兼容规则。

它只描述长期有效的契约，不描述某个具体宿主的 UI 或配置流程。

## 总体结构

当前驱动与用户态数据面内核采用三层结构：

1. `AppKernel`
2. `YumeDiskKMDF`
3. `YumeDiskSCSI`

逻辑链路如下：

```text
AppKernel
  -> CreateFile(YumeDiskKMDF custom interface)
  -> DeviceIoControl(YumeDiskKMDF)
YumeDiskKMDF
  -> session/watchdog/direct-I/O transport
  -> locate YumeDiskSCSI storageport interface
  -> AttachControl 换回 SubmitRoutine，槽命令直接调用，短命令仍走 IOCTL_SCSI_MINIPORT
YumeDiskSCSI
  -> Storport miniport
  -> expose SCSI targets
Windows
  -> disk.sys / classpnp / volmgr / file systems
```

当前桌面主线在这三层之上再套一层宿主：

```text
tauri-client
  -> BackendRust
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
```

## 组件职责

### AppKernel 与业务宿主

- 业务宿主持有实际存储介质、配置状态和宿主级运行时状态
- `AppKernel` 打开 `YumeDiskKMDF`，建立唯一控制会话
- `AppKernel` 周期性 heartbeat
- `AppKernel` 为每个磁盘维护独立 read workers、write workers 和 `WRITE_ACK_BATCH` flush worker
- 每个磁盘独立解释自己的 queue depth，不与其他磁盘共享数据面调度
- `AppKernel` 预投 `READ_BATCH` 和 `WRITE_BATCH`
- `AppKernel` 从 read batch 完成事件取到读请求后调用宿主读视图，在下一批 `READ_BATCH` 里回送 ack
- `AppKernel` 收到 write slot 后调用宿主暂存写入，在下一批 `WRITE_BATCH` 里回送 ack，或发送 `WRITE_ACK_BATCH`
- `AppKernel` 消费盘级事件：`TargetRemoved` 结算并移除 target；`StopPending` 把 staging 接管到介质缓冲后回 `AdoptStagingAck`
- 宿主负责 LBA overlap 下的数据一致性策略

当前实现：

- 每个磁盘不是“单线程 slot engine”
- 当前 `AppKernel` 数据面已经收敛为“每盘少量 read worker + 少量 write worker + 一个独立 write ACK flush worker”
- worker 数量是有上限的小常数，并发度主要由 in-flight slot depth 提供，而不是靠 `Q` 个线程硬堆出来

### YumeDiskKMDF

对外职责：

- 暴露 App 可枚举的自定义设备接口
- 保证 active session 唯一
- 感知 App file object 生命周期
- 维护 heartbeat watchdog
- 对 App IOCTL 做协议解析和 direct I/O buffer 获取

对内职责：

- 枚举并验证 `YumeDiskSCSI` storageport interface
- 持有与 App file object 同生命周期的 miniport `HANDLE + FILE_OBJECT + DEVICE_OBJECT`
- 代理短控制命令
- 为 `READ_BATCH` / `WRITE_BATCH` 发起异步 slot transport，并在 miniport 完成后完成原始 App `WDFREQUEST`
- 转发 `AdoptStagingAck` 到正在等待系统弹出的 target
- session close 时按固定顺序清理：`RemoveAllDisks | SessionClose -> drain in-flight slot I/O -> close miniport handle`

`YumeDiskKMDF` 不拥有磁盘介质，不做数据面排队策略，也不携带大 payload。

### YumeDiskSCSI

对系统职责：

- 响应标准 SCSI 指令
- 以多 Target 方式暴露盘
- 维护盘 presence 状态
- 对只读盘向系统宣告写保护，并统一拒绝系统 WRITE 请求
- 负责总线变化通知
- 完成原始 READ/WRITE SRB

对协议职责：

- 接收 `YumeDiskKMDF` 转发的私有 miniport 命令
- 每个 target 独立维护 read queue 和 write queue
- 维护 `PendingReadsByEventId`
- 维护 `PendingWritesByEventId` 和 write ACK bitmap
- 消费 App 预投 slots
- 处理 `READ_BATCH` 携带的 ack 和 `WRITE_ACK_BATCH`
- 处理 `START STOP UNIT(LoEj=1)`：先等在途写排空（上限 5 秒），再交付 `StopPending` 并等 `AdoptStagingAck`（3 秒）
- session close、reset、remove、cancel 时取消 slot 并失败完成 pending SRB

denseMem 例外：`YumeDiskSCSI` 持有 App 共享 section 的已锁定视图，在 `HwStartIo` 的提交者线程
直接读写媒体并完成 SRB。该路径只对 denseMem 生效；`YumeDiskSCSI` 不打开文件、不建网络连接、
不持有介质配置，文件盘、稀疏盘和网络盘仍走 `AppKernel` 数据面。介质指针和租约仍由
`AppKernel` 持有。见 [project-scope](../../overview/project-scope.md) 的 3.5.1。

## 设备发现

### App 到 YumeDiskKMDF

App 通过 `SetupDiEnumDeviceInterfaces` 枚举 `YumeDiskKMDF` 自定义 GUID，不直接枚举 `GUID_DEVINTERFACE_STORAGEPORT`。

驱动侧长期目标要求宿主在进入接口枚举前完成本地唯一性检查：

- 通过命名互斥体或等效锁保证单进程
- 通过 SetupAPI/ConfigMgr 枚举 `YumeDiskKMDF` Root/devnode 实例
- 通过 SetupAPI/ConfigMgr 枚举 `YumeDiskSCSI` Root/devnode 实例
- 缺失则安装驱动包并创建设备实例
- 重复则删除多余实例

补充当前事实：

- 当前 `AppKernel` 已经实现“通过 `SetupDiEnumDeviceInterfaces` 打开 `YumeDiskKMDF` 控制接口”
- 当前桌面主线尚不包含驱动包安装、devnode 创建和 devnode 去重

### YumeDiskKMDF 到 YumeDiskSCSI

`YumeDiskKMDF` 在内核中枚举 `GUID_DEVINTERFACE_STORAGEPORT`，再通过以下方式过滤出目标 miniport：

- 设备实例 ID
- Service 名称
- FriendlyName
- `QueryScsiInfo` 私有命令验证签名和组件版本

最终以 `QueryScsiInfo` 返回固定签名和组件版本作为确认手段。

打开 miniport 之后，`YumeDiskKMDF` 用 `ATTACH_CONTROL` 把 `YUMEDISK_CONTROL_ENDPOINT` 交给 `YumeDiskSCSI`，把数据面槽命令的入口注册过去：

- 槽命令（`READ_BATCH` / `WRITE_BATCH` / `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT` / `CANCEL_SLOT` / `AdoptStagingAck`）走这个例程指针，`YumeDiskKMDF` 在提交者的线程栈上直接调用，不再为每笔命令分配 IRP 或排队 work item。
- 短控制命令（`QUERY_KMDF_INFO` / `QUERY_SCSI_INFO` / `CREATE_DISK` / `REMOVE_DISK` 等）仍走 `IOCTL_SCSI_MINIPORT`。
- 例程返回 `STATUS_PENDING` 表示 token 被保留、完成后由注册的完成例程回调一次；其他返回值表示命令在调用内已经结算。
- 注册失败按 session 打开失败处理，不回落到每笔命令一条 IRP 的路径。`DETACH_CONTROL` 在 session 关闭时取回端点。

## 磁盘模型

### 多盘方式

使用多 Target 模型：

- `Path = 0`
- `Target = 0..N-1`
- `Lun = 0`

不使用单 Target 多 LUN 模型。

### Presence 模型

每个磁盘对象至少有以下状态：

- `Configured`
- `Present`
- `Removing`
- `Offline`

初始状态：

- `Configured = FALSE`
- `Present = FALSE`

额外约束：

- 整个系统只能存在一个有效 `YumeDiskSCSI` 适配器设备实例
- 多块盘都挂在这一个适配器下，以多 Target 形式暴露
- 无 App session 时所有盘都应为 not present

### 容量与块大小

每块盘至少记录：

- `SectorSize`
- `SectorCount`
- `DiskSize`
- `TargetId`
- `Generation`

`READ_CAPACITY` 和 `READ_CAPACITY16` 必须都正确实现。超过 2TB 的介质必须保证 `READ_CAPACITY16` 返回实际容量，`READ_CAPACITY` 返回 `0xFFFFFFFF` 封顶语义。

## 版本与兼容

当前不再单独维护 `ProtocolVersion`。统一改为“单一组件版本即协议门槛”：

- `YumeDiskKMDF`
- `YumeDiskSCSI`
- `AppKernel`

都只维护一个 `VersionBe`。

`VersionBe` 的格式固定为 `A.B.C.D` 四段十进制，每段范围 `0-255`，底层存储为大端序 `UINT32`。

版本号同时代表：

- 二进制版本
- 协议版本
- 行为契约版本

只要版本不一致，就默认协议不兼容，不再额外引入第二套 `ProtocolVersion` 判定。

兼容性只通过 `VersionBe` 相等判定，不再额外引入 `Features`、能力位或其他并行准入规则。

信息查询应拆成独立来源，不把“当前返回的是谁的版本”混在一个 `QueryInfo` 里：

- `QueryKmdfInfo`
- `QueryScsiInfo`

`AppKernel` 打开会话时必须执行严格版本校验：

1. 打开 `YumeDiskKMDF` 控制设备
2. 查询 `KMDF.VersionBe`
3. 查询 `SCSI.VersionBe`
4. 校验 `KMDF.VersionBe == AppKernel.VersionBe`
5. 校验 `SCSI.VersionBe == AppKernel.VersionBe`
6. 全部通过才允许进入工作态

任何一种情况都必须直接失败，不允许降级继续运行：

- `KMDF` 版本查询失败
- `SCSI` 版本查询失败
- `KMDF` 版本不等于 `AppKernel`
- `SCSI` 版本不等于 `AppKernel`
