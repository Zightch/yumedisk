# 体系与分工

## 定位

本文档定义驱动 / App 协议的总体分层、组件职责、设备发现方式、磁盘模型和版本兼容规则。
驱动的设计模型见 [`docs/projects/driver/model.md`](../../projects/driver/model.md)。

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
- `AppKernel` 为每个磁盘维护独立 read workers 和 write workers；事件消费是会话级的，每会话一个 event worker。写 ack 只随 `WRITE_BATCH` 携带，没有独立 ack flush worker
- 每个磁盘独立解释自己的 queue depth，不与其他磁盘共享数据面调度
- `AppKernel` 预投 `READ_BATCH` 和 `WRITE_BATCH`
- `AppKernel` 从 read batch 完成事件取到读请求后调用宿主读视图，在下一批 `READ_BATCH` 里回送 ack
- `AppKernel` 收到 write slot 后调用宿主暂存写入，在下一批 `WRITE_BATCH` 里回送 ack
- `AppKernel` 通过会话级事件通道消费盘级事件（记录带 `TargetId`）：`TargetRemoved` 结算并移除 target；`StopPending` 把 staging 接管到介质缓冲后按当前弹出 attempt 回 `AdoptStagingAck`
- 宿主负责 LBA overlap 下的数据一致性策略

数据面 worker、批次推进和自适应批槽见本文档的 [AppKernel 数据面 worker 与批次推进](#appkernel-数据面-worker-与批次推进)。

### AppKernel 数据面 worker 与批次推进

- 每个读 worker 固定一份批次上下文；每轮先投一批（上一批 ack + 本批读槽），完成就由 `AkDiskHandleReadBatchCompletion` 收割：逐笔把读数据写进该批输出缓冲的载荷区并组装 ack。收割到完成立即进入下一轮，没有新完成才等待；等待超时由该 target 的唯一 owner 发起一次冲刷。
- 读批槽数自适应：连续 3 次冲刷都攒不满才收缩；`READ_BATCH_RESULT.PendingReadCount` 够按 worker 分到积压时才回升，上限是该 worker 初始化时分配的最大槽数。`YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE` 只表示批因没有等待读而结束，不参与收缩判断。
- 每个写 worker 持有两套批次上下文：一套多槽小批装 4K~64K 写，一套单槽大批装 1 MiB 写，一笔写按“装得下这一片的最小槽”选择。`AkDiskHandleWriteBatchCompletion` 收割已完成批并组装下一批要携带的 ack；写 ack 只随 `WRITE_BATCH` 携带，worker 不派发独立 ack 命令，也没有单独的 ack 回刷线程。
- 读写 worker 都在收割到完成时立即开始下一轮，只有确认没有新完成才阻塞等待；写批槽数按与读侧相同的收缩/回升规则自适应。
- `GroupId` 固定为 worker 下标 + 1；微端口按组轮转填批（每轮每组一格，回绕），保证每个 worker 等待的批都被推进。写侧选中的批在填满前保持不变。
- 读 worker 每批只等一个完成事件；写 worker 一次等它所有在途写批的事件。建盘前 `AkDiskValidateParams` 校验 worker 数与 `queue_depth`，避免运行期才因超出 `WaitForMultipleObjects` 上限而失败。

### YumeDiskKMDF

对外职责：

- 暴露 App 可枚举的自定义设备接口
- 保证 active session 唯一
- 感知 App file object 生命周期
- 维护 heartbeat watchdog
- 对 App IOCTL 做协议解析和 direct I/O buffer 获取

对内职责：

- 枚举并验证 `YumeDiskSCSI` storageport interface
- 持有与 App file object 同生命周期的 miniport `FILE_OBJECT + DEVICE_OBJECT`（`IoGetDeviceObjectPointer`）
- 代理短控制命令
- 为 `READ_BATCH` / `WRITE_BATCH` 发起异步 slot transport，并在 miniport 完成后完成原始 App `WDFREQUEST`
- 转发 `AdoptStagingAck` 到正在等待系统弹出的 target
- session close 由 `SessionLock` 内一次状态选举选出的单个 owner 推进：在锁外发送 `RemoveAllDisks | SessionClose`，同时等待 `InFlightRequests`、`PendingSlots` 与 `ActiveSlots` 归零；所有构建一致，不设超时、不保留请求、不放弃句柄，结清失败表现为硬挂，并锁定 session；契约见 [关闭承诺、安全不变式与审计基线](./close-invariants.md)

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
- 每个 target 独立维护读批 / 读 fragment / 写批 / 写请求表
- 维护 per-target `Data.PendingReadList` 链表（`YD_READ_FRAGMENT`），按 `EventId` 查找待结算读
- 维护 per-target `Data.PendingWriteList` 链表和 `YD_WRITE_JOB.AckBitmap`
- 消费 App 预投 slots
- 处理 `READ_BATCH` 和 `WRITE_BATCH` 携带的 ack
- 处理 `START STOP UNIT(LoEj=1)`：作为生命周期队列的两段作业；受理时队列非空返回 `SRB_STATUS_BUSY`，第二段由 flush worker 等在途写排空（上限 5 秒），再通过会话级事件通道交付 `StopPending` 并等 `AdoptStagingAck`（3 秒）
- session close、remove、cancel 时取消 slot 并失败完成 pending SRB；reset/abort 在本虚拟设备上直接成功，不取消在途数据
- 现有 reset 屏障 / `ResetPaused` 代码保留但不再由命令触发（下一步清理）

盘级事件不再按盘路由：`POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT` 组成会话级事件通道，每会话最多一个挂起提交；`YUMEDISK_DISK_EVENT` 自带 `TargetId`，`StopPending` 与 `TargetRemoved` 共用这条通道。驱动侧没有 per-target 事件槽、latch 或每盘事件线程；`TargetRemovedPending` 只在该 target 的系统移除记录被应用消费前阻止重新建盘。

### 介质直通

`YumeDiskSCSI` 不为任何介质持有锁定的整段视图。可写文件盘的 section 视图经
`MmMapViewInSystemSpace` 映射进系统空间后保持 pageable，建盘不 page-in 整个镜像；该 target
自己的 PASSIVE_LEVEL media worker 按每笔 SRB 的范围 `IoAllocateMdl` +
`MmProbeAndLockPages`，`RtlCopyMemory` 之后 `MmUnlockPages` + `IoFreeMdl`。dense 内存盘
不提供 section，微端口只通过 AppKernel 给出的 DIRECT 指针写入。`YumeDiskSCSI` 不打开文件、
不建网络连接、不持有介质配置；介质指针、租约和 staging 仍由 `AppKernel` 持有。

唯一允许微端口直接访问介质的情形有两类：

- 该 target 有映射视图（可写文件盘）：由该盘 media worker 拷贝。锁页失败（介质离线、
  文件系统错误、section 被撤销）按 `STATUS_IO_DEVICE_ERROR` 收口，只失败这一笔 SRB。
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

每盘 media worker 是随建盘创建的常驻 PASSIVE 线程：队列、事件和线程句柄都属于
`YD_TARGET.Media`，不挂在 `DEVICE_CONTEXT` 上。`HwInitialize` 只为 255 个 target 初始化空的
`Media.Queue`、事件和 `Media.State`，不建线程。`CreateDisk` 拿到 section 视图并成功映射后，
`YdMediaStartWorker` 在 `TargetLock` 内记下线程句柄并置 `WorkerReady`；`PsCreateSystemThread`
由控制器线程发起，因为建盘作业本身就在 PASSIVE 上跑。没有 section 的盘不建媒体线程，读写一直走
slot/ack 路径。worker 每轮批量处理当前积压：在 `TargetLock` 内把队头标记 `Started`（不摘下，
flush 的水位检查能看到正在拷贝的那一笔），锁外 `IoAllocateMdl` + `MmProbeAndLockPages` 后拷贝，
完成 SRB 后再在锁内摘除并递减 `Media.Pending`。停止路径由控制器在拆除或 adapter 卸载时逐 target
触发：`YdMediaBeginClose` 置 `Media.Stopping`、记录关闭状态、清 `WorkerReady`，唤醒 worker 后立即
返回，控制器不等待。worker 自己完成剩余请求（按关闭状态）、解映射视图、置 `Media.Stopped`，并报告
`YD_EVT_MEDIA_TERMINATED`；adapter 卸载用的 `YdMediaStop` 才等 worker 的 Exit 事件。`YdMediaTryServe` 是单步入队接口：在 `TargetLock` 内复查
`Ready` / `Configured` / `MediaBase` / `WorkerReady` / `ResetPaused` 后分配媒体请求并入队，接管成功
返回 `TRUE` 并把完成责任交给 worker，否则返回 `FALSE` 让调用方继续走批量路径；worker 才是常驻
循环体。

dense 盘 DIRECT ACK 的拷贝点在 ack 结算线程，不在 media worker：`YdSettleWriteAck` 在锁内
确认该 range 首次结算成功、更新计数并决定是否完成之后解锁，按 `SourceVa` / `MediaVa` 拷贝，再把
需要完成的请求挂进 deferred list，SRB 完成在拷贝之后。重复或过期 ack 在锁内被拒绝，不会触发
第二次拷贝。`DenseMemoryMedia` 的唯一实现在 `host-media`，由 `rust-cli` 与 `tauri-client` 共用；
`SparseMemoryMedia` 只由 `tauri-client` 持有。

## 系统侧与应用侧的职责分层

系统侧（Windows 存储栈和 `YumeDiskSCSI` / `YumeDiskKMDF` / `AppKernel` 数据面）只保证一件事：系统自己持有的脏数据尽快交给应用。系统不负责远端持久化，也不负责应用缓存的落盘。

应用侧拥有介质、客户端缓存、写回、重试和诊断。两层的语义互相独立：

- 设备向系统声明没有写缓存（`MODE SENSE(0x08)` 报 `WCE = 0`，并拒绝 `MODE SELECT` 重新打开）时，系统不会把写留在自己手里。这不要求应用关闭自己的缓存：设备写缓存和应用缓存是两层的配置。
- 快速删除和安全删除表达的是同一个意思：系统侧不留脏数据、写入尽快交给应用；拔出时不需要额外 flush。应用是否要 flush 自己的缓存，由应用决定。
- `WRITE` SRB 在应用接受并回 ack 时完成，驱动不追远端，也不检查应用是否真正落盘；ack 之后的写入结果完全由应用负责。

安全删除在本项目里的定义是：系统侧把已经产生的写全部交给应用，应用对每一笔写完成 ack；之后这些写在应用缓存、远端和物理介质上的最终结果由应用决定。它不是“数据已经写到远端”的承诺，也不是跨层的持久化保证。

判断一个行为属于哪一层是讨论的前提。系统的保证、应用的保证和远端存储的保证是三件事，不合并成一个跨层承诺，也不要求一层去同步另一层的状态。这条原则是 app-owned media 架构在缓存和生命周期上的直接推论；具体 flush 水位与落盘边界见 [io-lifecycle](./io-lifecycle.md#flush-与落盘边界)。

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

`YumeDiskKMDF` 为每块盘建一个 SCSI 子适配器；创建 PDO 之后不再枚举或轮询
`GUID_DEVINTERFACE_STORAGEPORT`，也不发起 `QueryScsiInfo`。`YumeDiskSCSI` 在
`HwInitialize` 完成后通过 `IOCTL_YUMEDISK_ADAPTER_STATE` 反向上报 FDO/PDO、
`VersionBe` 和启动状态。`KMDF` 只接受内核态、PDO/FDO 与本次建盘匹配的上报：

- 身份来自 PDO 本身，不做字符串过滤；
- 版本等于 `YUMEDISK_COMPONENT_VERSION_BE`：本次建盘成功；
- 版本不等：本次建盘以 `STATUS_REVISION_MISMATCH` 失败；
- 没有上报就一直等，不超时、不重试。

打开 miniport 之后，`YumeDiskKMDF` 用 `ATTACH_CONTROL` 把 `YUMEDISK_CONTROL_ENDPOINT` 交给 `YumeDiskSCSI`，把数据面槽命令的入口注册过去：

- 槽命令（`READ_BATCH` / `WRITE_BATCH` / `SUBMIT_EVENT_SLOT`）走这个例程指针，`YumeDiskKMDF` 在提交者的线程栈上直接调用，不再为每笔命令分配 IRP 或排队 work item；`POST_EVENT_SLOT` 由 KMDF 本地翻成 `SUBMIT_EVENT_SLOT`。
- 短控制命令（`QUERY_KMDF_INFO` / `CREATE_DISK` / `REMOVE_DISK` / `REMOVE_ALL_DISKS` / `CANCEL_SLOT` / `AdoptStagingAck` 等）仍走 `IOCTL_SCSI_MINIPORT`。
- 例程返回 `STATUS_PENDING` 表示 token 被保留、完成后由注册的完成例程回调一次；其他返回值表示命令在调用内已经结算。
- 注册失败按 session 打开失败处理，不回落到每笔命令一条 IRP 的路径。`DETACH_CONTROL` 在 session 关闭时取回端点。

## 磁盘模型

### 多盘方式

使用多 Target 模型：

- `Path = 0`
- `Target = 0..254`
- `Lun = 0`
- 每个 target 只有一个 LUN（`MaximumNumberOfLogicalUnits = 1`）

不使用单 Target 多 LUN 模型。

### Presence 模型

每个磁盘对象至少有以下状态：

- `Lifecycle`：`Empty` / `Ready` / `Removing`（`Creating` 保留；建盘受理是 `Empty -> Ready` 的一次提交）
- `Configured`
- `SystemConfirmed`
- `UaPending`
- `EjectPending`

初始状态：

- `Lifecycle = Empty`
- `Configured = FALSE`

额外约束：

- 整个系统只能存在一个有效 `YumeDiskSCSI` 适配器设备实例
- 多块盘都挂在这一个适配器下，以多 Target 形式暴露
- 无 App session 时所有盘都应为 not present

### 容量与块大小

每块盘至少记录：

- `SectorSize`
- `SectorCount`
- `TargetId`
- 实例身份：同一 target 的 lifecycle 作业串行执行，拆除 sweep 完成前 target 不回到空；对外的单调序号（弹出 attempt）只增不减。不设 `Generation` 字段。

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

`AppKernel` 打开会话时只查询并校验 `KMDF` 版本：

1. 打开 `YumeDiskKMDF` 控制设备
2. 查询 `KMDF.VersionBe`
3. 校验 `KMDF.VersionBe == AppKernel.VersionBe`
4. 全部通过才允许进入工作态

`KMDF` 版本查询失败或版本不等于 `AppKernel` 时必须直接失败，不允许降级继续运行。

`SCSI` 是 `KMDF` 建出来的子设备，没有子设备时它在语义上就是“不清楚”，因此不提供独立的
`QueryScsiInfo`，也不在 `AkOpen` 阶段查询。`YumeDiskSCSI` 在 `HwInitialize` 完成后通过
`IOCTL_YUMEDISK_ADAPTER_STATE` 反向上报自己的版本；`KMDF` 用它和
`YUMEDISK_COMPONENT_VERSION_BE` 比对：

- 相等：PDO 建立完成，创建成功；
- 不相等：本次 `CreateDisk` 直接以 `STATUS_REVISION_MISMATCH` 失败。

每次建盘都重新校验，不缓存上一次 `SCSI` 上报的版本。
