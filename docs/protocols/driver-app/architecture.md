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
YumeDiskKMDF (ROOT\YumeDiskKMDF, 一个根总线)
  -> session / 盘行 / 子设备总线 / watchdog / direct-I/O transport
  -> 每块盘报告一个 SCSI 子设备 PDO (YUMEDISK\SCSIADAPTER\<DiskHandle>-<generation>)
  -> 子适配器在 HwInitialize 末尾反向上报 FDO/PDO/VersionBe/Endpoint/Status
  -> 上报成功即交出控制端点；槽命令与全部控制命令直连 SubmitRoutine，不经过 IOCTL_SCSI_MINIPORT
YumeDiskSCSI (每块盘一个子适配器，只有 bus0/target0/lun0)
  -> Storport miniport / 单单元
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
- `AppKernel` 按会话事件中的 `DiskHandle` 路由到盘。`StopRequest` 请宿主做可逆准备，AK 回 `StopResponse` 后用本地 `StopResult` 通知提交状态；只有 `DeviceRemoved` 确认系统移除
- 宿主负责 LBA overlap 下的数据一致性策略

数据面 worker、批次推进和自适应批槽见本文档的 [AppKernel 数据面 worker 与批次推进](#appkernel-数据面-worker-与批次推进)。

### AppKernel 数据面 worker 与批次推进

- 每个读 worker 固定一份批次上下文；每轮先投一批（上一批 ack + 本批读槽），完成就由 `AkReadHandleCompletion` 收割：逐笔把读数据写进该批输出缓冲的载荷区并组装 ack。收割到完成立即进入下一轮，没有新完成才等待；等待超时由该盘的唯一 owner 发起一次冲刷。
- 读写批槽数各自自适应，共用同一副骨架：建盘时起始槽数取 `min(8, ceil(QueueDepth / WorkerCount), YUMEDISK_*_BATCH_MAX_SLOTS)`，不小于 1；连续 3 次批没填满才收缩，收缩不设冷却；回升要过 10 ms 冷却（`AK_SLOT_GROW_COOLDOWN_MS`），冷却由整盘共享的 tick 限流。两侧的收缩步长和回升目标不同：
  - 读侧收缩直接取本批完成数。回升要求批已填满、`READ_BATCH_RESULT.PendingReadCount` 不小于本批槽数且不小于读 worker 数，再按 `当前槽数 + ceil(PendingReadCount / ReadWorkerCount)` 一次补齐，上限是该批缓冲的槽容量。
  - 写侧收缩一次最多砍一半，且不小于 1。回升要求批已填满且 `WRITE_BATCH_RESULT.PendingWriteCount` 不小于本批槽数，目标直接取 `ceil(PendingWriteCount / WriteWorkerCount)`，低于当前槽数时不回升，上限是该批缓冲的槽容量。
  - `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE` 只表示批因没有等待读而结束，不参与收缩判断。
- 每个写 worker 持有两套批次上下文：一套多槽小批装 4K~64K 写，一套单槽大批装 1 MiB 写，一笔写按“装得下这一片的最小槽”选择。`AkWriteHandleCompletion` 收割已完成批并组装下一批要携带的 ack；写 ack 只随 `WRITE_BATCH` 携带，worker 不派发独立 ack 命令，也没有单独的 ack 回刷线程。
- 读写 worker 都在收割到完成时立即开始下一轮，只有确认没有新完成才阻塞等待。
- 读批的 `GroupId` 固定为 worker 下标 + 1；微端口按组轮转填批（每轮每组一格，回绕），保证每个读 worker 等待的批都被推进。写批不使用分组：微端口按“装得下这一片的最小槽”选批，选中后在填满前保持不变。
- 读 worker 每批只等一个完成事件；写 worker 一次等它所有在途写批的事件。建盘前 `AkDiskValidateParams` 校验 worker 数与 `queue_depth`，避免运行期才因超出 `WaitForMultipleObjects` 上限而失败。

### YumeDiskKMDF

对外职责：

- 暴露 App 可枚举的自定义设备接口
- 保证 active session 唯一
- 感知 App file object 生命周期：会话身份只由文件句柄绑定，入站 `SessionId` 不作为授权依据，转发时由 KMDF 重写
- 维护 heartbeat watchdog
- 对 App IOCTL 做协议解析和 direct I/O buffer 获取

对内职责：

- 维护每块盘的盘行（`DiskHandle` + `generation`）、子设备 PDO 和 SCSI 控制端点
- 报告子设备、等待子适配器反向上报启动结果，并按组件版本结算建盘
- 校验 `StopResponse` 并唤醒 SCSI 工作线程。同意答复由该线程提交移除后完成
- 为 `READ_BATCH` / `WRITE_BATCH` 发起异步 slot transport，并在 miniport 完成后完成原始 App `WDFREQUEST`
- 交付会话级事件：每会话一个挂起 `POST_EVENT_SLOT`、每盘一条弹出裁决等待项（`UrgentStops`）、会话级待消费表（`EventPending`）；SCSI 的 `StopRequest` 经 `StopRoutine` 反向回调进入 KMDF
- session close 由 `SessionLock` 内一次状态选举选出的单个 owner 推进：翻到 `Closing`、唤醒并等控制操作归零、逐盘冷拔并等各自子设备消失、取消应用事件提交、撤销仍活动的槽 owner、等 `InFlightRequests` / `PendingSlots` 归零；所有构建一致，不设超时、不保留请求、不放弃句柄，结清失败表现为硬挂，并锁定 session；契约见 [关闭承诺、安全不变式与审计基线](./close-invariants.md)

`YumeDiskKMDF` 不拥有磁盘介质，不做数据面排队策略，也不携带大 payload。

### YumeDiskSCSI

对系统职责：

- 响应标准 SCSI 指令
- 每个子适配器只暴露一个单元（bus0/target0/lun0），一块盘一个子适配器
- 维护该单元的 presence / 弹出状态
- 对只读盘向系统宣告写保护，并统一拒绝系统 WRITE 请求
- 负责总线变化通知
- 完成原始 READ/WRITE SRB

对协议职责：

- 接收 `YumeDiskKMDF` 转发的私有 miniport 命令
- 每个单元独立维护读事件 / 读批 / 写任务 / 写批 / ACK 位图 / 写事件 close 队列
- 维护本单元的待读表（按 `EventId` 查找待结算读）和待写表
- 消费 App 预投 slots
- 处理 `READ_BATCH` 和 `WRITE_BATCH` 携带的 ack
- 处理 `START STOP UNIT(LoEj=1)`：单元按自身状态受理（`Ready` 且无 `EjectPending` 才进入；`Terminated` 直接成功；`Creating` / `Preparing` / `Removing` 或已有弹出返回 `SRB_STATUS_BUSY`），flush worker 按水位排空（上限 5 秒），再通过 `StopRoutine` 反向回调请 KMDF 交付 `StopRequest` 并等应用 `StopResponse`（`Deadline` 截止，最多 3 秒；同意时由 SCSI 在单元锁内裁决，锁外完成答复）
- session close、remove、cancel 时取消槽并失败完成 pending SRB；reset/abort 在本虚拟设备上直接成功，不取消在途数据

事件不再经过 SCSI 事件通道：`DeviceRemoved` 由 KMDF 在弹出收尾或外部停止的拆除路径生成，
`StopRequest` 由 SCSI 在弹出排水完成时通过 `CONFIGURE_UNIT` 交出的 `StopRoutine` 反向回调
请求 KMDF 交付（回调等裁决完成后把结果交还 SCSI）。KMDF 侧每会话一个挂起应用事件提交
（`POST_EVENT_SLOT`，每会话最多一个）、每盘一条正在等待的弹出裁决（`UrgentStops`）和会话级
待消费表（`EventPending`，固定 64 条，按 `DiskHandle` 合并）；记录 `YUMEDISK_DISK_EVENT`
自带 `DiskHandle`，`StopRequest` 另带 `Deadline`（非偏置时间）。`POST_EVENT_SLOT` 在 KMDF
本地应答，不转发 SCSI；驱动侧没有 per-target 事件槽、latch、SCSI 事件通道或每盘事件线程。

### 介质直通

`YumeDiskSCSI` 每块盘一个子适配器、一个单元；路径模式在建盘时固定，之后不切换：

- **页路径（可写文件盘）**：应用在 `CREATE_DISK.Flags` 里显式置 `Page` 位并提供
  `MediaSection`。KMDF 校验并引用 section 对象，`ConfigureUnit` 时 SCSI 把它映射进系统
  空间，要求视图覆盖整个磁盘；映射只建 pageable 视图，不预锁定、不建分段 MDL。
  `ConfigureUnit` 只把单元推进到 `Preparing`；HwInitialize 创建的常驻 worker 随后送达
  `PrepareReady`，
  成功才 `Ready` 并发总线变化。`HwStartIo` 的页路径只做：单元锁内准入、取得 rundown、
  页写时 `PageWrites++`、入页请求队列并唤醒单元 PASSIVE page worker，随后返回让 SRB
  挂起。worker 对每笔请求重新 `IoAllocateMdl` + `MmProbeAndLockPages`（读
  `IoReadAccess`、写 `IoModifyAccess`），在锁外拷贝，完成后递减页写计数并完成 SRB。
  页读不进入 flush 谓词。
  锁页失败只失败这一笔 SRB；建盘不因磁盘大小失败，页路径不按容量设上限。
- **槽路径**：没有映射视图，读写走 `AppKernel` 数据面的 slot/ack 流程。dense 内存盘在
  `READ_BATCH_ACK.PayloadVa` 里给出自有读缓冲，在 `WRITE_ACK_RANGE` 里给 `DIRECT` 标志和
  `SourceVa` / `MediaVa`；可写文件盘退回批量路径的写也可以走 `DIRECT`，`MediaVa` 指向同
  一个文件映射。DIRECT 拷贝在结算这笔 ack 的提交线程上完成，SRB 在拷贝之后完成。
- **只读文件盘**不建映射，也不提供 section：读走 `READ_BATCH` 的宿主复制路径
  （`read_bytes` 由宿主实现：先覆盖未提交的 staging，再对文件句柄 `read_locked`），
  ack 不带 `PayloadVa`，由 `PayloadOffset` 指向本批 payload 缓冲；写被 SCSI 只读标志
  拒绝。这样文件句柄的底层 I/O 错误可以归属到当前 SRB，而不是变成无法归属的缺页失败。

页路径不会在运行期回退到槽路径：配置成功就按视图服务，配置失败就建盘失败。未按扇区对齐
的文件、稀疏盘、只读文件盘和网络盘都不交 section，一直走 slot/ack 路径。页路径不按磁盘
容量设上限，也没有超限回落槽路径的分支；只有 section 不可用或视图不覆盖磁盘时建盘失败。

dense 盘 DIRECT ACK 的拷贝点在 ack 结算线程：先在单元锁内确认该 range 首次结算成功、
更新计数并决定是否完成，解锁后按 `SourceVa` / `MediaVa` 拷贝，再把需要完成的请求挂进
deferred list，SRB 完成在拷贝之后。重复或过期 ack 在锁内被拒绝，不会触发第二次拷贝。
`DenseMemoryMedia` 的唯一实现在 `host-media`，由 `rust-cli` 与 `tauri-client` 共用；
`SparseMemoryMedia` 与 `DenseMemoryMedia` 都在 `host-media`，由 `rust-cli` 与 `tauri-client` 共用；稀疏盘按首次写入分配 4 KiB 页，因此可以创建远大于物理内存的盘。

单元拆除时先关门、置 `Removing`，标记页请求队列 Aborted 并唤醒 page worker；worker 把
未执行请求以 `CANCELLED` 完成并退出后，拆除路径再等读/写/页写计数归零、等 rundown 释放，
最后解映射视图。拆盘不会在 page worker 仍可能访问视图时释放它。

## 系统侧与应用侧的职责分层

系统侧（Windows 存储栈和 `YumeDiskSCSI` / `YumeDiskKMDF` / `AppKernel` 数据面）只保证一件事：系统自己持有的脏数据尽快交给应用。系统不负责远端持久化，也不负责应用缓存的落盘。

应用侧拥有介质、客户端缓存、写回、重试和诊断。两层的语义互相独立：

- 设备向系统声明没有写缓存（`MODE SENSE(0x08)` 报 `WCE = 0`；`MODE SELECT` 对 `WCE = 1` 请求按成功空操作处理，不改变声明）时，系统不会把写留在自己手里。这不要求应用关闭自己的缓存：设备写缓存和应用缓存是两层的配置。设备管理器切换移除策略时会在重启设备的流程里下发 `WCE = 1` 的 `MODE SELECT`，拒绝会让策略页要求重启电脑。
- 快速删除和安全删除表达的是同一个意思：系统侧不留脏数据、写入尽快交给应用；拔出时不需要额外 flush。应用是否要 flush 自己的缓存，由应用决定。
- 槽路径的 `WRITE` SRB 在已发分片全部结算且没有锁外拷贝在飞时完成（全部 seq 已发出且都成功才成功；首错后不再派发新分片，失败同样等已发分片结算）；完成后事件终态进 close 队列，由下一个写批结果（含零槽冲刷）的 `Closed[]` 把 `{EventId, Status}` 交给宿主。宿主按 `Status` 提交或回滚 staging。页路径在单元 page worker 完成拷贝时完成；驱动不追远端，也不检查应用是否真正落盘。ack 之后的写入结果完全由应用负责。

安全删除在本项目里的定义是：系统侧把已经产生的写全部交给应用，应用对每一笔写完成 ack；之后这些写在应用缓存、远端和物理介质上的最终结果由应用决定。它不是“数据已经写到远端”的承诺，也不是跨层的持久化保证。

判断一个行为属于哪一层是讨论的前提。系统的保证、应用的保证和远端存储的保证是三件事，不合并成一个跨层承诺，也不要求一层去同步另一层的状态。这条原则是 app-owned media 架构在缓存和生命周期上的直接推论；具体 flush 水位与落盘边界见 [io-lifecycle](./io-lifecycle.md#flush-与落盘边界)。

## 设备发现

### App 到 YumeDiskKMDF

App 通过 `SetupDiEnumDeviceInterfaces` 枚举 `YumeDiskKMDF` 自定义 GUID，不直接枚举 `GUID_DEVINTERFACE_STORAGEPORT`。

驱动侧长期目标要求宿主在进入接口枚举前完成本地唯一性检查：

- 通过命名互斥体或等效锁保证单进程
- 通过 SetupAPI/ConfigMgr 枚举 `YumeDiskKMDF` Root/devnode 实例
- `YumeDiskSCSI` 不是根实例：它由 KMDF 总线按盘创建为子设备，宿主不枚举、不创建
- 缺失则安装驱动包并创建 KMDF 根设备实例
- 重复则删除多余实例

补充当前事实：

- 当前 `AppKernel` 已经实现“通过 `SetupDiEnumDeviceInterfaces` 打开 `YumeDiskKMDF` 控制接口”
- 当前桌面主线尚不包含驱动包安装、devnode 创建和 devnode 去重

### YumeDiskKMDF 到 YumeDiskSCSI

`YumeDiskKMDF` 为每块盘建一个 SCSI 子适配器；创建 PDO 之后不再枚举或轮询
`GUID_DEVINTERFACE_STORAGEPORT`，也不发起 `QueryScsiInfo`。`YumeDiskSCSI` 在
`HwInitialize` 完成后通过 `IOCTL_YUMEDISK_ADAPTER_STATE` 反向上报 FDO/PDO、
`VersionBe`、启动状态和控制端点（`YUMEDISK_CONTROL_ENDPOINT` 按值内嵌）。
`KMDF` 只接受内核态、PDO/FDO 与本次建盘匹配的上报：

- 身份来自 PDO 本身，不做字符串过滤；
- 版本等于 `YUMEDISK_COMPONENT_VERSION_BE`、端点 `Size` 与 `sizeof(YUMEDISK_CONTROL_ENDPOINT)` 相等、
  `SubmitRoutine` 与 `MiniportContext` 非零：本次建盘成功，盘行保存端点并持有
  storport FDO 引用；
- 任一项不等：本次建盘以 `STATUS_REVISION_MISMATCH` 失败，不持有引用；
- 没有上报就一直等，不超时、不重试。

端点随启动上报交出，没有单独的 attach 握手。之后的命令全部直接调用
`SubmitRoutine`：

- 槽命令（`READ_BATCH` / `WRITE_BATCH` / `CANCEL_SLOT` / `WATCH_UNIT_STOP`）走这个
  例程指针，`YumeDiskKMDF` 在提交者的线程栈上直接调用，不再为每笔命令分配 IRP 或排队
  work item；`POST_EVENT_SLOT` 只在 KMDF 本地处理，不调用 SCSI。SCSI 侧没有事件命令
  （`SUBMIT_EVENT_SLOT` 已删除，命令号 28 保留为空洞）。
- 同步控制命令（`CONFIGURE_UNIT` / `REMOVE_UNIT` / `DETACH_CONTROL` /
  `STOP_RESPONSE` / `NOTIFY_DATA_CHANGED`）也走同一个例程指针，调用线程同步等结果。
  没有 `IOCTL_SCSI_MINIPORT` 控制路径，也没有 StorPort 回落；端点未挂或适配器正在
  停止时返回明确状态。`REMOVE_UNIT` 因此不会排在它要清理的系统 SRB 后面。
- 例程返回 `STATUS_PENDING` 表示 token 被保留、完成后由本次提交传入的完成例程回调
  一次；其他返回值表示命令在调用内已经结算。返回 `STATUS_PENDING` 不代表完成回调
  还没有发生：入队函数可以立刻排空同一个槽并在同一线程上完成回调，提交方必须先登记
  token 再调用。
- `DETACH_CONTROL` 在该盘删除或子适配器停止时撤掉端点并停止弹出裁决（端点未挂时幂等
  成功）；KMDF 在这之后才释放 storport 设备对象引用。

## 磁盘模型

### 多盘方式

每块盘一个 SCSI 子适配器：

- 一个 KMDF 根总线实例（`ROOT\YumeDiskKMDF`）
- 每块盘一个子适配器 PDO（`YUMEDISK\SCSIADAPTER\...&<DiskHandle>-<generation>`）
- 每个子适配器只有 `Path = 0`、`Target = 0`、`Lun = 0`
- 每个子适配器只有一个单元（`MaximumNumberOfTargets = 1`、`MaximumNumberOfLogicalUnits = 1`）

不使用单适配器多 Target / 多 LUN 模型。一个会话最多 16 块盘，由 KMDF 的盘行数限制。

### Presence 模型

KMDF 盘行与 SCSI 单元各有自己的状态，不合成一张表：

- KMDF 盘行：`Free` / `Starting` / `Configuring` / `Ready` / `Stopping` / `EjectPending` / `Removing`
- SCSI 单元：`Creating` / `Preparing` / `Ready` / `Removing` / `Terminated`

初始状态：盘行 `Free`，单元 `Creating`。额外约束：

- 整个系统只有一个有效 `YumeDiskKMDF` 根总线实例
- 每块盘挂在自己的 SCSI 子适配器下，一块盘一个单元，不共享适配器
- 无 App session 时没有盘行，也不会有子适配器
- `UaPending` 与 `EjectPending` 是单元 `Ready` 的子状态，不是独立生命周期阶段

### 容量与块大小

每块盘至少记录：

- `SectorSize`
- `SectorCount`
- `DiskSizeBytes`
- `DiskHandle`

容量使用 64 位扇区数；超过 2 TiB 的盘由 `READ CAPACITY(16)` 报告容量，读写使用
`READ(16)` / `WRITE(16)`。`READ CAPACITY(16)` 接受 8 字节的短探测长度（只填 last LBA），
避免部分存储栈先探测 last LBA 时把 32 字节响应判成 overrun。
- 实例身份：盘行另有 `generation`，由 KMDF 会话单调分配；子设备实例 ID、child list
  描述、端点提交和事件完成都带它，迟到的完成按它丢弃。`DiskHandle`（应用可见句柄）、
  盘行下标、`generation` 是三件事，不混用。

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
`IOCTL_YUMEDISK_ADAPTER_STATE` 反向上报自己的版本和控制端点；`KMDF` 用它和
`YUMEDISK_COMPONENT_VERSION_BE` 比对，并校验端点 `Size` / `SubmitRoutine` / `MiniportContext`：

- 全部相等且端点形状合法：PDO 建立完成，创建成功，盘行保存端点；
- 版本或端点形状不符：本次 `CreateDisk` 直接以 `STATUS_REVISION_MISMATCH` 失败。

每次建盘都重新校验，不缓存上一次 `SCSI` 上报的版本。

控制端点没有独立版本号：端点交接结构、命令和所有行为契约都由 `VersionBe` 唯一决定，端点自身的形状由 `Size` 校验。
