# I/O 与生命周期

## 定位

本文档定义驱动 / App 协议中的 session 生命周期、系统读写流程、ACK 语义、取消模型、状态机和清理事实。

## 会话建立与销毁

### 会话建立

- 宿主调用 `AppKernel` 打开 `YumeDiskKMDF`
- `YumeDiskKMDF` 建立唯一 session（第二个应用打开返回 `SHARING_VIOLATION`）
- 会话建立不接触 SCSI：子适配器按盘创建，启动结果由它自己反向上报

### 会话保活

- `AppKernel` 周期性发送 heartbeat
- `YumeDiskKMDF` 检查 heartbeat 超时
- KMDF 本地处理应用心跳：更新 `LastHeartbeat`、重挂看门狗并应答，不转发 SCSI

### 会话销毁

以下任一情况都视为会话结束：

- 宿主主动关闭句柄
- 宿主进程崩溃
- heartbeat 超时
- KMDF file cleanup

结果：

- 逐盘冷拔全部磁盘
- 取消 pending App slots
- 失败完成 pending system SRB
- 以 `CANCELLED` 完成挂起的事件提交
- 锁定该 session，直到 file object 关闭

补充约束：

- 系统侧取消逻辑只追到 `SCSI`
- 宿主不维护额外的全链路取消协议
- late `READ_BATCH` ack / `WRITE_BATCH` ack 到达后，由 `SCSI` 判断对应系统请求是否已经取消或不存在

## 盘管理

### 创建磁盘

输入：

- 消息头 `DiskHandle`（AppKernel 分配的不透明盘句柄）
- 容量（`SectorCount` / `DiskSizeBytes`）
- 扇区大小
- `ReadOnly`
- `FriendlyName`
- `Flags` 的 `Page` 位，以及页路径的 `MediaSection`

约束：

- 必须已有有效 App session
- 同一 `DiskHandle` 同时只能对应一块盘；存活盘行仍占用该句柄时返回
  `STATUS_OBJECT_NAME_COLLISION`，有未消费的 `StopRequest` / `DeviceRemoved` 记录时返回
  `STATUS_DELETE_PENDING`
- 建盘不是队列作业：每个建盘事务在自己的调用线程上完成，同一句柄的并发只有一个能拿到
  盘行；`Starting` / `Configuring` 盘行由建盘事务持有，此时 `RemoveDisk` 返回
  `STATUS_DEVICE_BUSY`
- 会话关闭中，所有控制命令返回 `STATUS_DELETE_PENDING`
- 建盘先报告子设备 PDO，再等子适配器在 `HwInitialize` 末尾反向上报；版本或端点形状不等时
  本次建盘以 `STATUS_REVISION_MISMATCH` 失败。启动上报最多等 30 秒（内核兜底），关闭、
  移除、child 消失会主动唤醒等待
- 启动上报成功后盘行进入 `Configuring`；这条上报已经交出控制端点。KMDF 调用 `ConfigureUnit`
  （单元进入 `Preparing`）、提交单元监视，然后等待 SCSI 常驻 Prepare worker 的 `PrepareReady`
  请求到达（最多 30 秒）
- `PrepareReady` 到达后的提交顺序固定为：盘行锁内记录成功决定并把盘行推进到 `Ready` →
  以成功完成 `PrepareReady` 请求 → 最后才完成 `CREATE_DISK`。SCSI 的 prepare worker 在
  `PrepareReady` 请求完成之后才把单元推进到 `Ready` 并发总线变化，因此不会被建盘线程抢先。
  应用看到 `CREATE_DISK` 成功时单元已是 `Ready`，不再有 `CreateDisk` 返回与单元暴露之间的
  `Preparing` 窗口
- 任一步失败（SCSI 报失败、child 消失、关闭取消握手、等待超时）时 KMDF 以失败完成
  `CREATE_DISK` 并回滚盘行：先以失败/取消完成挂起的 `PrepareReady`，再按拆除路径收尾；
  建盘失败的盘不产生 `DeviceRemoved`
- SCSI 的 `PrepareReady` 发送失败时不补发失败通知、不重试：一次失败就把单元推进到
  `Terminated`。请求带 FDO/PDO，不带会话
- SCSI 单元状态是 `Creating -> Preparing -> Ready`：`ConfigureUnit` 只进入 `Preparing`，
  `PrepareReady` 成功后才 `Ready` 并发总线变化
- `CREATE_DISK` 完成前（盘行 `Starting` / `Configuring`），同一 `DiskHandle` 的 `REMOVE_DISK`
  返回 `STATUS_DEVICE_BUSY`
- `ReadOnly != 0` 时，对系统暴露为只读盘；只读写保护只在 `SCSI` 生效，不在 `AppKernel` 和业务层并行决策

### 删除磁盘

输入：

- 指定 `DiskHandle`，或删除全部

行为：

- 不排全局生命周期队列；会话 `Closing` / `Closed` → `STATUS_DELETE_PENDING`，会话
  `Broken` → `STATUS_DEVICE_NOT_READY`；盘行 `Starting`、`Configuring`（建盘事务进行中）、
  `Removing` 或冷拔中返回 `STATUS_DEVICE_BUSY`，
  行不存在返回 `STATUS_NOT_FOUND`，其余直接受理；`RemoveAllDisks` 逐盘处理，不受全局
  队列影响，返回首个真实失败，单个盘被其他事务持有产生的 `STATUS_DEVICE_BUSY` /
  `STATUS_NOT_FOUND` 不覆盖成功
- 立即将目标盘标记为 not present
- 取消该盘 pending slots
- 失败完成该盘 pending READ/WRITE SRB
- 按 [`close-invariants.md` §2.1](close-invariants.md#21-拆除顺序单一来源) 的固定顺序
  停单元、撤销本盘槽、`Detach`、关闭端点、移除子设备，等子设备消失后释放盘行
- 通知系统总线变化

删盘按物理热拔出的激进策略处理，不等待文件系统完成卸载。

写路径的收尾不一定是同步的：已经占好 `WRITE_BATCH` 槽、payload 正在锁外拷入
App 缓冲的排水片段仍持有该写请求和批对象的引用。删除、弹出之后的
`DeviceRemoved`/移除，以及 abort，只把请求和批从队列摘走并写好最终状态，
完成推迟到最后一个排水片段（读/写 sweep 和单元停止都遵守这条规则）。`START STOP UNIT`
弹出本身不走这条摘队路径，它先按水位等待 ACK。因此 `RemoveDisk` 返回、甚至
`DeviceRemoved` 事件已经交付时，仍可能有少量 WRITE SRB 或写槽 owner 尚未完成；
App 在这些 completion 到达之前不能复用它投出的 `WRITE_BATCH` 输出缓冲。

### 系统弹出与 staging 接管

系统侧（资源管理器“弹出”、设备管理器、`IOCTL_STORAGE_EJECT_MEDIA`）把弹出翻译成 `START STOP UNIT(LoEj=1)`。弹出由该盘的 SCSI 单元受理，排进该子适配器唯一的 flush worker，不受全局队列或其他盘影响；是否受理由本单元状态决定。驱动按下面顺序处理：

1. 单元按自身状态收口：`Ready` 且没有 `EjectActive` → 进入弹出流程；`Terminated` → 直接成功；`Creating` / `Preparing` / `Removing` 或已有弹出在跑 → `SRB_STATUS_BUSY`。
2. 单元标记 `EjectPending`，取当前弹出 attempt 与事件水位。之后的新写一律返回 `SRB_STATUS_ERROR` + sense `ABORTED COMMAND`；不用 `NO_DEVICE`，避免 classpnp 摘掉设备或重试。
3. flush worker 按水位排空在途写：槽写按 `EventId` 在 `PendingWriteList` 里跟踪，只有编号不大于水位的 job 全部结算（片段拷完、ack 齐、DIRECT 拷贝结束）后才算排空；页路径只统计在飞页写，页读不参与。槽路径还要等 `Writes == 0`、`WriteCloseList` 清空且携带终态的批完成回调返回（`WriteCloseDeliveries == 0`）：成功与失败终态都等已发分片全部结算后进入 close 队列，再由宿主下一次投的批结果带回。推进方是宿主持续的投批或空闲零槽 flush（空转最长 100 ms），等待方是本单元，不另设定时器。水位之后到达的批量写属于下一次 flush，不阻塞本次弹出。排水位最多等 5 秒，超时按弹出失败完成 SRB，设备保留，不进入接管。
4. 排空后 SCSI flush worker 调用 `CONFIGURE_UNIT` 交出的 `StopRoutine`（KMDF `ControlSessionRequestStop`）。KMDF 在会话锁内登记本条 `StopRequest`（`UrgentStops`，每盘最多一条），唤醒挂起的 `POST_EVENT_SLOT` 交付记录，并在截止时间 `min(now + 3 秒, Deadline)` 内等应用 `StopResponse`；裁决作为回调返回值交还 SCSI。记录带 `DiskHandle`，事件的 `Flags` 携带当前弹出 attempt，`Deadline` 是非偏置时间。
5. 应用接管 staging 之前，AppKernel 先把已经完成的写批结果处理完：批结果处理在写 worker 上，控制事件在会话事件线程上，两者不是同一个顺序队列，所以 AppKernel 在调用应用 `on_event` 之前对写 worker 做一次结果栅栏——发一个代次，等每个写 worker 完成一轮批结果处理后应答。驱动只在所有写事件终态（close）都已送进结果缓冲之后才经 `StopRoutine` 交付 `StopRequest`，因此栅栏成立时“closed 已送进结果缓冲”等价于“宿主已经按 `Status` 收口 staging”：失败事件已经回滚，应用的接管不会带走它们的数据。推进方是写 worker，等待方是会话事件线程；不新增线程、重试或超时。
6. 应用在 3 秒内回 `StopResponse`，并在 `Attempt` 中回显该 attempt；应用侧接管（把 staging 记录和介质取到自己手里）的等待上限是 2 秒，其余 1 秒留给 100 ms 事件轮询和应答传输。可能阻塞的写回在应答之后执行，不占这段预算。
7. 驱动只接受当前等待的 `DiskHandle`、`Attempt` 且未过期的 `StopResponse`（`Status` 只允许 `0`、`STATUS_CANCELLED` 或 `STATUS_UNSUCCESSFUL`）；其它以上 `STATUS_INVALID_PARAMETER` 拒绝。
8. `Status == 0` 时完成弹出 SRB，系统随后移除 unit；成功后单元停止、`EjectPending` 清除。没有 ack、超时或 `Status != 0` 时按弹出失败完成 SRB，设备保留，应用状态不变；失败时清 `EjectPending` 并重新接受新写，单元保持 `Ready`，下一次弹出可以重走。
9. 只有 `Status == 0` 的裁决返回后才进入冷拔语义：`YdUnitEjectFinish` 置单元
   `Removing` 并调用 `YdUnitStopMedia`，sweep 读/写队列和 posted 批，以 `CANCELLED`
   完成残留系统 SRB 与槽 owner。KMDF 的 finalize work item 成功后在
   `ControlDiskTeardown` 里等 `SubmitRefs`、撤销该盘 generation 的槽 owner、`Detach`、
   关闭端点，交付 `DeviceRemoved` 并移除子设备。顺序见
   [`close-invariants.md` §2.1](close-invariants.md#21-拆除顺序单一来源)。
   ack 之前没有任何一侧取消；失败/超时路径不进入这一步。

会话关闭 / 强杀不等待这套 5 + 3 秒预算：关闭路径直接冷拔每一块盘，盘行置 `Removing`，
直连 `RemoveUnit` 让单元置 `Removing` 并 abort 正在排空/等 ack 的 flush worker，挂起的
事件提交以 `STATUS_CANCELLED` 完成，弹出 SRB 按取消收口。即使安全弹出正在等 ack，
关闭也立即取消，ack 预算不再生效。

CDB 先解析成意图，再按意图执行：

- `START STOP UNIT`（0x1B）：`START=0,LoEj=1` → 弹出；`START=0,LoEj=0` → 刷新缓存，`NO_FLUSH=1` 时直接成功；`START=1`（LoEj 任意）→ 装载/启动，虚拟介质没有额外动作，直接成功。`IMMED=1` 且意图为弹出时直接回 ILLEGAL REQUEST（sense 0x05/0x24）：异步弹出没有可报告的受理结果，驱动不保留这条路径。
- `SYNCHRONIZE CACHE(10)`（0x35）和 `SYNCHRONIZE CACHE(16)`（0x91）→ 刷新缓存；两者都不解释 LBA/块数范围，按整盘排空。`SYNCHRONIZE CACHE` 走 CDB 路径，单元在 `Preparing` 期间尚未暴露给系统，系统不会在该窗口下发它，因此没有 `Preparing → SRB_STATUS_BUSY` 的映射。

`NO_FLUSH` 在弹出路径不改变行为：虚拟介质没有独立写缓存，已 ack 写必须通过 `StopRequest` 接管后才停止；`NO_FLUSH` 被忽略，弹出仍需接管 staging。

应用侧的 `Syncing` / `Invalid` / `disk-cache-busy` 处理见 [tauri-client 网络实现](../../projects/tauri-client/network.md) 与 [rust-cli 网络实现](../../projects/rust-cli/network.md)。

### 应用侧拔出与系统弹出：两个拆除入口

拆除一块盘只有一套实现：在盘锁内 `take` 出介质和 staging 记录，接管与析构都在锁外。入口的区别只在 staging 里“已 ack、未提交”记录的去向：

- **系统弹出 / `DeviceRemoved`（接管）**：`START STOP UNIT(LoEj=1)` 走上一节的排空与 `StopRequest` 流程，应用把记录交给介质的独立缓冲后回 `StopResponse`；`DeviceRemoved` 没有驱动在等 ack，应用先接管再删盘。两条路径都不丢已 ack 写：接管成功后写回由介质负责，`RawFileMedia` 的接管会 `FlushViewOfFile` + `sync_all`。
- **应用侧拔出 / 删除（默认接管）**：用户在宿主里卸载或删除本机盘时，走与关闭相同的拆除入口，先把 staging 记录交给介质再析构。本机盘不会因为宿主动作丢掉已 ack、未提交的写。
- **网络盘冷拔（显式丢弃）**：用户拔出一块网络盘并在数据损坏确认框里确认后，宿主走显式的 cold-eject 入口。staging 里已 ack、未提交的记录和介质自己的 pending cache 一起丢弃，不再尝试写回远端；宿主记录被丢弃的片段数。这是唯一允许不接管 staging 的拆除路径，普通删盘、系统弹出和关闭都不使用它。

`StopResponse` 的 `Status == 0` 只表示应用已经接管记录。接管路径先回 ack、再执行可能阻塞的 `adopt_pending` 写回；因此 ack 里的 `remaining` 是回 ack 那一刻还没写完的条数，不等于写回结束后的结果。

### 系统移除与 DeviceRemoved 交付

系统移除（PnP / `ScsiUnitRemove`）不再使用每盘事件槽。SCSI 在单元拆除时完成挂起的单元监视，
KMDF 在弹出收尾或外部停止时生成 `DeviceRemoved`，写入会话级待消费表 `EventPending` 或直接
交付挂起的事件提交；记录带 `DiskHandle`。`POST_EVENT_SLOT` 全会话最多一个挂起提交；
`EventPending` 固定 64 条，按 `DiskHandle` 合并（同一盘只保留最新一条 `DeviceRemoved`）。
有挂起提交时 KMDF 立即交付一条记录（先取 `UrgentStops` 中可交付的 `StopRequest`，再取
`EventPending`），没有时记录留在表里，下一次 `POST_EVENT_SLOT` 取走即消费。表满时 KMDF
把会话置 `Broken` 并以错误完成挂起提交，不静默丢记录。存活盘行占用同一 `DiskHandle` 时
建盘返回 `STATUS_OBJECT_NAME_COLLISION`，有未消费记录时返回 `STATUS_DELETE_PENDING`。

拆除顺序见 [`close-invariants.md` §2.1](close-invariants.md#21-拆除顺序单一来源)：SCSI
单元先停用并 sweep 读/写队列和已投批，KMDF 在停单元之后、`Detach` 之前撤销该盘槽
owner，数据面命令以 `CANCELLED` 完成，随后才交付 `DeviceRemoved` 并移除子设备。应用
看到 `DeviceRemoved` 时，该盘的数据面命令已经完成，不需要再等批完成回调。冷拔不发
`DeviceRemoved`，只产生 `DeviceRemoved` 的弹出自带唯一一次交付。

单元还在 `Preparing` 时收到系统移除：SCSI 不完成 PnP 移除 SRB，先等 `PrepareReady`
结果（`PrepareDoneEvent`）。成功则单元先 `Ready` + 总线变化，再立即按待处理移除收尾；
失败/取消则直接 `Terminated`。SCSI 的 PrepareReady 发送失败一次即终态、不补发失败通知：
总线 IOCTL 通道整体不可用时 KMDF 收不到请求，建盘线程停在等待，只能由关闭会话或移除
设备收尾；这是环境/上游窗口，驱动不加超时，也不把 UnitWatch 失败当作出口。SCSI 侧的
PnP 移除仍因单元已 `Terminated` 而继续。

系统移除可能由 PnP 推迟到重启（设备被占用、可移动介质等）。推迟期间适配器还在跑，
KMDF 不发 `DeviceRemoved`，应用侧看到的是心跳失败 / `broken`；这是平台行为，不是驱动遗漏。

盘的身份按 `DiskHandle` + `generation` 隔离：旧子设备的迟到完成先在 KMDF 比 `generation`，
不会命中复用了同一 `DiskHandle` 的新盘行。应用不需要为了规避旧 unit 而轮换自己的 target 编号。

## 系统读盘流程

前置分支：该盘建盘时选了页路径，且单元 `Ready`、请求范围合法时，READ 由 `HwStartIo`
在单元锁内准入并入页请求队列，SRB 保持挂起；单元 PASSIVE page worker 取出该请求，按请求
`IoAllocateMdl` + `MmProbeAndLockPages(IoReadAccess)`，在锁外从 section 视图拷进 SRB
缓冲，解锁并释放 MDL 后完成 SRB。整条路径不经过 `AppKernel`。页路径不会回退到批量流程：
视图不可用或请求非法就按状态失败。批量流程只服务槽路径。

1. 系统向 `YumeDiskSCSI` 发出 READ
2. `YumeDiskSCSI` 为该请求分配 `eventId`（一个 READ SRB 一个事件，不再分段）
3. `YumeDiskSCSI` 把该请求填入一个已投出的 `READ_BATCH` 槽
4. `YumeDiskKMDF` 完成 App 的 `READ_BATCH`
5. 宿主读视图读取数据
6. `AppKernel` 把数据写进该槽的载荷区，下一次投批时在 `READ_BATCH_ACK` 里回送这笔读
7. `YumeDiskSCSI` 结算 ack、从载荷区复制数据、完成原始 READ SRB；同一条 `READ_BATCH` 同时投出下一批槽

## 系统写盘流程

前置分支：该盘建盘时选了页路径，且单元 `Ready`、非只读、未在弹出等待时，WRITE 由
`HwStartIo` 准入并入队，`PageWrites++`，SRB 保持挂起；page worker 按请求
`IoAllocateMdl` + `MmProbeAndLockPages(IoModifyAccess)`，在锁外从 SRB 缓冲拷进 section
视图，完成后 `PageWrites--` 并完成 SRB。整条路径不经过 `AppKernel`；弹出等待期间的新写
按 ABORTED COMMAND 拒绝。页路径不会回退到批量流程；批量流程只服务槽路径。

1. 系统向 `YumeDiskSCSI` 发出 WRITE
2. `YumeDiskSCSI` 为原始 WRITE 分配 `eventId`
3. `YumeDiskSCSI` 按 write slot capacity 拆出 `seq/totalSeq`
4. `YumeDiskSCSI` 把 fragment 填入已投出的 `WRITE_BATCH` 槽
5. `YumeDiskKMDF` 完成 App 的 `WRITE_BATCH`
6. 宿主暂存当前 fragment
7. `AppKernel` 在下一批 `WRITE_BATCH` 里携带 ack，确认一个或多个 `eventId + seq range`
8. `YumeDiskSCSI` 用 bitmap 落账；一个原始 WRITE 的结果是原子的：全部 fragment 成功
   ack 且没有锁外排水片段 / DIRECT 拷贝在飞时 SRB 成功；任一 fragment 失败时 SRB
   失败，不要求未发出的 fragment 到齐。SRB 完成后事件进入单元 close 队列，驱动按
   自己的记账算出该事件的终态：成功终态在已发 fragment 全部被 ack 消费后交付，
   成功与失败终态都等全部已发分片结算后才进入 close 队列（首错后不再派发新分片），
   由后续 `WRITE_BATCH_RESULT.Closed[]` 把 `{EventId, Status}` 回传，只对至少发过一个
   分片的事件交付。宿主按 `Status` 收口 staging：`0` 提交，负值回滚/丢弃；这是写事件
   介质的唯一终态来源（见 [command-set](./command-set.md) 的写批结果字段）。
   批级状态只表示命令是否被受理，驱动侧受理后一律成功。

排水片段在锁外把 SRB 数据拷进 App 的 WRITE_BATCH 输出缓冲，并为此持有一份
请求引用。成功路径下，原始 WRITE SRB 在全部 fragment 都 ack、且没有任何排水片段或
DIRECT ACK 拷贝仍在读它的缓冲之后才完成；失败路径只要没有锁外拷贝在飞就完成。
因此正常路径下它可能在最后一次 ack 处理完之后、由最后一个排水片段完成。

## flush 与落盘边界

设备写缓存的声明方式与系统侧、应用侧的保证边界见 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)。`SYNCHRONIZE CACHE` / `SRB_FUNCTION_FLUSH` 只保证一件事：该单元已经接收的写全部结算。槽路径按 `EventId` 水位判定：只等水位之前的写结算（应用 ack），水位之后到达的写给下一次 flush，持续写入不会把一次 flush 拖到超时；flush 不等写事件的 `Closed[]`——staging 的提交/回滚不影响 flush 的语义，等它会把每次 fsync 拖到宿主空闲投批的间隔。页路径没有 `EventId` 水位，flush 只等 `PageWrites` 归零，即所有在飞页拷贝完成。页写可能被系统页调度拖住，flush 会跟着等——这是页路径刻意依赖系统页调度能力的设计后果，不是驱动该补超时或兜底的地方（见 `lifecycle-guarantees.md` §5）。这里的“等页拷贝完成”也覆盖拆除时的页拷贝排空。

文件盘的映射页写回不发生在 flush 里。`RawFileMedia` 在宿主接管 staging（`adopt_pending`）和 `Drop`（宿主退出或删盘）时执行 `FlushViewOfFile` + `File::sync_all`。系统弹出路径先回 `StopResponse` 再执行 `adopt_pending`：写回失败只能记日志，不能把已经发出的成功 ack 改判为失败，因为记录的所有权已经转移给介质。非 ack 路径（`DeviceRemoved`）同步执行接管，失败时记录原样放回 staging，随后删盘入口再接管；这条路径没有驱动在等 ack，不存在“保留设备”的语义。只有安全删除（资源管理器弹出、托盘安全删除硬件）接管 staging；关闭、应用侧拔出/删除、失效清理和确认后的退出都按 Discard 丢弃 staging 记录和介质 pending cache，失败只记日志。

按 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)，写 ack 之后这些写在应用缓存、远端和物理介质上的最终结果由应用负责；驱动不追远端，也不检查应用是否真正落盘。

安全删除的定义与三层保证的边界见 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)；本节只保留 flush 水位和落盘边界。

## ACK 语义

- 读侧 ack 与投槽合并在同一条 `READ_BATCH`：读数据跟着上一批的 ack 回来，本批同时投出新槽
- 写侧 ack 合并在下一批 `WRITE_BATCH` 里；独立的 `WRITE_ACK_BATCH` 命令已删除
- 系统侧取消只追到 `SCSI`；`App` 只需要继续按正常路径回 ACK
- `SCSI` 在 ACK 到达时再判断对应系统请求是否仍存在
- 读侧：单条 ack 找不到 `eventId`，若 `EventId` 在该单元已发出的读事件范围内，表示事件存在过、现已消失（remove/close/cleanup 等），结果用 `READ_BATCH_RESULT.AckGoneBitmap` 标为 gone，`App` 按位回滚/丢弃该事件的 staging；范围外才是协议错误，计入 `AckFailureCount` / `AckFailureStatus`
- 写侧：同样“事件已不在”的 ack 只回 `WRITE_BATCH_RESULT.AckStatus` 的逐项码 `1`；未知事件、重复 ack、越界回 `2`。逐项码只用于发现协议违规，写 staging 不按 ack 收口，只等 `Closed[].Status`。读批三字段与写批逐项码是两套语义，不能互换解读
- 写事件终态只有一个来源：原始 WRITE SRB 完成后，成功与失败终态都在全部已发分片结算、排水片段与 DIRECT 拷贝归零后才建 close（首错后不再派发新分片；成功要求全部 seq 都已发出且都 ack）。close 队列不再有“待消费数”或 ack 位图，每个事件最多一条 `{EventId, Status}`，`WRITE_BATCH_RESULT.ClosedCount` / `Closed[]` 每次最多 32 条，超出的顺延；宿主按 `Status` 提交或回滚 staging。close 之后同 `EventId` 的迟到 ack 只回逐项码 `1`（事件已不在），不再消费，也不改变已经交付的终态
- 磁盘移除/关闭直接放弃还没交付的 close，不逐事件要求宿主确认；宿主靠 `DeviceRemoved` / close 清理 staging
- reset/abort 在本虚拟设备上是 no-op：命令直接成功，不取消在途数据；真正丢掉的写只能来自 remove/close/cleanup
- 单个 range 失败或无效只体现在逐项码和 `Closed[]` 上，不导致整条控制命令失败；写批受理后一律以 `STATUS_SUCCESS` 完成
- 重复 ACK、越界 ACK、未投递 seq ACK 必须被显式识别，便于定位 App 侧错误或取消竞态

### ACK 中的宿主指针

ACK 里的地址字段由应用填写，驱动不校验，也不判断它属于哪个地址空间。

- 批头的 `KernelVa` / `Capacity` 由 KMDF slot proxy 用
  `WdfRequestRetrieveOutputWdmMdl` 取输出 MDL，再用
  `MmGetSystemAddressForMdlSafe` 填成 METHOD_OUT_DIRECT 输出缓冲的系统映射；应用在
  请求里填 0，转发前被覆盖。
- ack 的 `PayloadVa` / `PayloadOffset` / `SourceVa` / `MediaVa` 由应用填写，指向它自己
  的媒体缓冲或本批输出缓冲。这些缓冲在 ack 结算时已经可用，驱动不判断它们属于哪个
  地址空间，也不做范围校验。

驱动只查非零、长度上限和事件 / seq 范围；拷贝放在 `__try/__except` 里，失效地址按
`STATUS_INVALID_USER_BUFFER` 返回，不 bugcheck。

`YumeDiskSCSI` 与 `YumeDiskKMDF` 都不得对这些字段调用 `ProbeForRead` /
`ProbeForWrite`，也不得按指针值判断地址空间。`2c7822f1` 曾加过一组 `ProbeFor*`，
结果 proxy 路径的内核地址被判成 `STATUS_INVALID_USER_BUFFER`，所有读 / 写 ack 被拒、
网络盘无法枚举分区，随后整组删除。

审计不得再以“ack 指针没有校验”“地址空间不明”“proxy 应该覆盖这些字段”上报同一
问题。要改这条契约，先改本节，并在提交说明里写清新的地址来源。

## 取消模型

取消只在 `YumeDiskSCSI` 处理，不额外实现一套“系统取消一路追到 App，再由 App 回取消 ACK”的全链路复杂取消协议。

固定如下：

- 系统侧 `Cancel / Remove / SessionClose` 追到 `SCSI` request completion；`Reset / Abort` 直接成功，不取消在途数据
- `SCSI` 负责取消或失败完成原始系统 `READ/WRITE SRB`，并清理自己的 pending / issued request 状态
- 已经发给 App 的 posted slot 不要求同步追回；App 可以继续按正常路径在 `READ_BATCH` / `WRITE_BATCH` 里回 ACK
- 当 App 的 ACK 晚到时，由 `SCSI` 再判断原始系统请求是否还存在；原始 SRB 已完成、
  事件已进入 close 队列或已交付后，迟到的 ACK 不再有分片可结算：写批逐项码回 `1`
  （事件已不在），不修改介质，也不改变已经交付的终态
- 如果原始请求已不存在、close 也已释放，`SCSI` 只把这次 ACK 当作 stale、cancelled 或 not found 处理，不重新拉起系统取消链路，也不把整盘判死
- App 发 `CANCEL_SLOT` 只 retire 对应批的 owner，不完成已经发给系统的 SRB；这些 SRB 由后续 ack 结算，或者在 remove/close sweep 中统一完成。`CANCEL_SLOT` 是应用提前释放 batch 的协作路径；会话关闭不依赖它，KMDF 在停单元之后、`Detach` 之前撤销所有仍活动的槽 owner
- SRB 状态与 sense 的映射固定为：`CANCELLED` → `SRB_STATUS_ABORTED` + sense `ABORTED COMMAND`（0x0B/0x00）；`IO_TIMEOUT` → `SRB_STATUS_TIMEOUT` + 0x0B/0x00；`INSUFFICIENT_RESOURCES` → `SRB_STATUS_INSUFFICIENT_RESOURCES` + 0x0B/0x00；`DEVICE_BUSY`（Preparing 等不可服务窗口）→ `SRB_STATUS_BUSY` + SCSI status 0x08；页路径弹出等待期间的写由命令入口直接按 `SRB_STATUS_ERROR` + 0x0B/0x00 拒绝；sense key 0x04 `HARDWARE ERROR` 只用于真实设备错误

reset / abort 在当前虚拟设备上是 no-op：abort、reset device、reset logical unit、reset bus
都直接以成功完成，不取消在途读写，也不摘队列。真正丢掉的写只来自 remove / close /
cleanup 的单元 sweep：单元置 `Removing`，读/写 sweep 摘除待处理请求，已开始的锁外拷贝由
最后一个持有者按取消状态完成，页路径等 rundown 和页写计数归零后才解映射。

读路径语义：

- `READ_BATCH` 里的 ack 到达时，如果 `EventId` 已不存在，`SCSI` 直接返回
  `YUMEDISK_STATUS_EVENT_GONE`（范围内）或 `STATUS_NOT_FOUND`（范围外）
- 这类 late read ACK 只影响该事件本身，不影响后续读

写路径语义：

- `WRITE_BATCH` 携带的 ack 到达时，`SCSI` 对每个 range 独立判断是否仍然有效
- stale / cancelled range 只在 batch result 的逐项 `AckStatus` 码里体现（gone 为 `1`，无效为 `2`），不让整条 batch 控制命令崩掉；staging 只按 `Closed[]` 收口
- 写错误或取消只影响对应原始 write，不直接把盘判死，也不阻断后续写

## 状态机

### 会话状态机

```text
NoSession
  -> AppOpen
SessionActive
  -> Running
Running
  -> HeartbeatLost / FileCleanup / AppClose
Closing
  -> 等待控制操作归零
  -> 逐盘冷拔（按 close-invariants.md §2.1：置 Removing、直连 RemoveUnit 停单元并以
     CANCELLED 完成系统 SRB、撤销该盘已提交槽、Detach、关闭端点、
     移除子设备并等它消失）
  -> 等全部子设备消失、通知引用归零
  -> 以 CANCELLED 取消挂起的 POST_EVENT_SLOT 并清空 EventPending
  -> 按会话撤销活动表里剩余的槽 owner（应用请求 / 监视，均 CANCELLED）
  -> 等 InFlightRequests / PendingSlots 归零
       -> 结清:
            Closed
       -> 结清失败（驱动 bug）:
            所有构建都永久阻塞（硬挂），state 停在 Closing
```

进入 `Closed` 后，该 file object 的后续 IOCTL 直接失败，不允许用新的 heartbeat 或 slot 把 session 救活。

### READ 状态机

```text
SystemReadSrb
  -> 页路径:
       单元准入 + rundown + 页写计数(写) + 入队
       -> page worker 每请求锁页/拷贝
       -> SrbCompleted
  -> 槽路径:
       AllocateEventId
       -> 单元待读表
       -> fill posted READ_BATCH
       -> READ_BATCH_ACK (结算这笔读并投出下一批槽)
       -> CopyToSrbBuffer
       -> SrbCompleted
```

异常路径：

- `SessionClose`
- `DiskRemoved`
- `Cancel`
- `InvalidAck`

这些路径都以失败完成或取消结束。

### WRITE 状态机

```text
SystemWriteSrb
  -> 页路径:
       单元准入 + rundown + 页写计数 + 入队
       -> page worker 每请求锁页/拷贝
       -> SrbCompleted
  -> 槽路径:
       AllocateEventId
       -> SplitIntoSeqFragments
       -> 单元待写表
       -> fill posted WRITE_BATCH slots
       -> WRITE_BATCH ack ranges
       -> AckBitmap
       -> SrbCompleted when all seq acked and DrainFragments / DirectCopiesPending are zero
          (failure: as soon as no copy is in flight, missing seq need not arrive)
       -> WriteClose queue: Closed[] ({EventId, Status}); success waits for every issued fragment, failure is delivered as soon as out-of-lock copies drain
```

异常路径：

- `SessionClose`
- `DiskRemoved`
- `Cancel`
- `FragmentFailure`
- `InvalidAck`

这些路径不能留下没有完成者的 pending SRB 或失效的 slot 引用：摘除时若还有排水
片段或 DIRECT ACK 拷贝在使用请求，队列所有权引用转移给最后一个持有者，由它按
摘除时写好的最终状态完成；写批在 `InFlight != 0` 时只置取消标记，由最后一个
写完 payload 的排水片段完成。

## 热插拔与清理策略

删除盘的动作顺序固定：

1. 标记目标盘 `Lifecycle = Removing`（盘行 `Removing`，单元关门）
2. 直连 `RemoveUnit`：SCSI 在单元锁内置 `Removing`/`AbortRequested`，从该单元的待读/待写
   表中摘除相关 READ/WRITE 请求并写好最终状态，以 `CANCELLED` 完成系统 SRB。命令不走
   StorPort 队列
3. 取消或完成 `InFlight == 0` 的 posted slot；`InFlight != 0` 的写批交给排水片段收摊
4. 完成不再被排水片段或 DIRECT ACK 拷贝引用的 pending SRB，其余只转移所有权
5. 等页路径/批量拷贝计数归零，解映射 section 视图，通知 Storport 总线变化

session close 必须覆盖全部盘行。KMDF 的关闭顺序：

- 关闭状态选举，后到者等同一个关闭完成事件
- 等控制操作归零，逐盘冷拔；`Starting` / `Configuring` 盘行先由建盘事务回滚，未回滚的
  残留行由 close 强制收口，每行等自己的子设备。盘行先置 `Removing`，
  通过 `ControlSlotSubmitControl` 直连 `RemoveUnit`：SCSI 在单元锁内置 `Removing` 和
  `AbortRequested` 后 sweep 读/写队列，以 `CANCELLED` 完成系统 SRB。所有控制命令都走
  子适配器启动上报交出的 `SubmitRoutine`，不走 StorPort 队列，也不会被它要清理的 SRB
  挡住
- 每盘按 [`close-invariants.md` §2.1](close-invariants.md#21-拆除顺序单一来源) 的固定
  顺序收尾：停单元之后、`Detach` 之前撤销该盘 generation 的已提交槽，然后 `Detach`、
  关闭端点、`ControlBusRemoveChild`；子设备移除不会被应用 slot 请求挡住
- 等全部子设备消失、磁盘接口通知引用归零
- 以 `STATUS_CANCELLED` 取消挂起的 `POST_EVENT_SLOT`，清空 `EventPending`
- 按会话再扫一遍活动槽表：应用请求完成 `STATUS_CANCELLED`，监视和事件槽走各自的
  完成入口。这次扫描兜底没有命中逐盘代次的槽
- 等 `InFlightRequests` / `PendingSlots` 归零，释放会话资源

平台前提：full-duplex miniport 可以在任意 PASSIVE 线程调用 `StorPortNotification`；
控制命令不再经过 StorPort，`HwStartIo` 只处理数据 SRB 与 PnP SRB（PnP 移除 SRB 由
StorPort 在 PASSIVE 交付）。

结清失败没有第二条路：所有构建都阻塞在关闭路径，表现为硬挂。不存在“放弃句柄、保留请求和
缓冲”的 abandon 路径。

## 错误处理

### 会话丢失

- 删除全部盘
- 撤销全部活动槽 owner（应用请求、监视、事件）；应用先发 `CANCEL_SLOT` 只是提前释放
- 直连 `RemoveUnit` sweep 系统 READ/WRITE SRB，以 `CANCELLED` 完成
- 失败完成全部 pending SRB
- 关闭全部盘行、子设备和控制端点，等运行时 `PendingSlots` / `InFlightRequests`
  归零，并锁定 session
- 锁定 session

### 启动检查失败

- 不进入工作态
- 不允许建盘
- 记录错误原因并退出

### READ_BATCH ack 错误

- 只失败完成对应 READ SRB
- 不把磁盘判死
- 不影响后续独立 READ
- 如果系统侧该 read 已经不存在，允许返回 `STATUS_NOT_FOUND` 或 `STATUS_CANCELLED`

### 写 ACK range 错误

- 被拒绝的 ack 数量与第一条失败状态记录到 `WRITE_BATCH` result
- stale / cancelled ACK 可返回 `STATUS_NOT_FOUND` 或 `STATUS_CANCELLED`
- 不因为单个 ACK range 失败让整条控制命令失败
