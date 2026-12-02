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
- `AppKernel` 消费盘级事件：`TargetRemoved` 结算并移除 target；`StopPending` 把 staging 接管到介质缓冲后按当前弹出 attempt 回 `AdoptStagingAck`
- 宿主负责 LBA overlap 下的数据一致性策略

数据面 worker 与批次推进结构见 [运行时结构约定](../../development/runtime-structure.md)。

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
- session close 由原子 CAS 选出的单个 owner 推进：在锁外发送 `RemoveAllDisks | SessionClose`，同时等待 in-flight slot 与 pending slot 归零；关闭预算用完时 abandon 剩余请求，仍继续关闭 miniport handle 并锁定 session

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
- 维护 per-target `Queue.PendingReads` 链表，按 `EventId` 查找待结算读
- 维护 per-target `Queue.PendingWrites` 链表和 write ACK bitmap
- 消费 App 预投 slots
- 处理 `READ_BATCH` 携带的 ack 和 `WRITE_ACK_BATCH`
- 处理 `START STOP UNIT(LoEj=1)`：先等在途写排空（上限 5 秒），再交付 `StopPending` 并等 `AdoptStagingAck`（3 秒）
- session close、reset、remove、cancel 时取消 slot 并失败完成 pending SRB
- reset/abort 不只等队列摘除：未 `Started` 的媒体请求摘除完成，已 `Started` 的标
  `Aborted`，worker 在拷贝闸门内复查后跳过介质并按取消完成；同时还要等旧实例的
  DIRECT ACK 锁外拷贝。等待与 5 秒 deadline 的细节见
  [io-lifecycle](./io-lifecycle.md)

介质直通：`YumeDiskSCSI` 不为任何介质持有锁定的整段视图。可写文件盘的 section 视图经
`MmMapViewInSystemSpace` 映射进系统空间后保持 pageable，建盘不 page-in 整个镜像；该 target
自己的 PASSIVE_LEVEL media worker 按每笔 SRB 的范围 `IoAllocateMdl` +
`MmProbeAndLockPages`，`RtlCopyMemory` 之后 `MmUnlockPages` + `IoFreeMdl`。dense 内存盘
不提供 section，微端口只通过 AppKernel 给出的 DIRECT 指针写入。`YumeDiskSCSI` 不打开文件、
不建网络连接、不持有介质配置；介质指针、租约和 staging 仍由 `AppKernel` 持有。

唯一允许微端口直接访问介质的情形有两类：

- 该 target 有映射视图（可写文件盘）：由该盘 media worker 拷贝。锁页失败（介质离线、
  文件系统错误、section 被撤销）返回 `YumeMediaFaulted`，worker 把它映射成
  `STATUS_IO_DEVICE_ERROR`，只失败这一笔 SRB。
- App 在 ack 里提供了指针：dense 盘的读在 `READ_BATCH_ACK.PayloadVa` 里给出自有缓冲地址，
  写在 `WRITE_ACK_RANGE` 里给 `DIRECT` 标志和 `SourceVa` / `MediaVa`；可写文件盘退回批量
  路径的写也走这一条，`MediaVa` 指向同一个文件映射。都由结算这笔 ack 的 App 线程拷贝。

只读文件盘不在这两类直通情形内：它不建映射，既不交 section 也不提供 `source_ptr`，读走
`READ_BATCH` 的宿主复制路径（`AkDiskCopyReadData` -> `read_bytes` -> `read_locked`
文件句柄），ack 不带 `PayloadVa`，由 `PayloadOffset` 指向本批 payload 缓冲；写被 SCSI
只读标志拒绝。这样文件句柄的底层 I/O 错误可以归属到当前 SRB，而不是在驱动直接
`RtlCopyMemory` 映射页时变成无法归属的缺页失败。

没有映射视图、请求超过 adapter 最大传输长度、或者该盘 worker 还没就绪时，读写不在这条
直通路径上服务，继续走 `AppKernel` 数据面的 slot/ack 流程；未按扇区对齐的文件、稀疏盘、
只读文件盘和网络盘一直走这条路径。dense 盘同样走 slot/ack 流程，只是 ack 里带上面两种指针。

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
- `Instance`（target 实例号：`CreateDisk` 在 `InstanceLock` 内递增；PnP 移除、pending I/O 结算和事件投递都校验该实例号）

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
