# I/O 与生命周期

## 定位

本文档定义驱动 / App 协议中的 session 生命周期、系统读写流程、ACK 语义、取消模型、状态机和清理事实。

## 会话建立与销毁

### 会话建立

- 宿主调用 `AppKernel` 打开 `YumeDiskKMDF`
- `YumeDiskKMDF` 建立唯一 session
- `YumeDiskKMDF` 打开并验证 `YumeDiskSCSI` miniport handle

### 会话保活

- `AppKernel` 周期性发送 heartbeat
- `YumeDiskKMDF` 检查 heartbeat 超时
- heartbeat 不转发给 `YumeDiskSCSI`

### 会话销毁

以下任一情况都视为会话结束：

- 宿主主动关闭句柄
- 宿主进程崩溃
- heartbeat 超时
- KMDF file cleanup

结果：

- 删除全部磁盘
- 取消 pending App slots
- 失败完成 pending system SRB
- 锁定该 session，直到 file object 关闭

补充约束：

- 系统侧取消逻辑只追到 `SCSI`
- 宿主不维护额外的全链路取消协议
- late `READ_BATCH` ack / `WRITE_BATCH` ack 到达后，由 `SCSI` 判断对应系统请求是否已经取消或不存在

## 盘管理

### 创建磁盘

输入：

- 目标 `TargetId`
- 容量
- 扇区大小
- `ReadOnly`

约束：

- 必须已有有效 App session
- 一个 `TargetId` 同时只能对应一块盘
- 建盘 / 删盘按生命周期队列 FIFO 执行，不返回 `BUSY`；Create 需要 target 为 `Empty`，`Ready` 返回 `STATUS_OBJECT_NAME_COLLISION`，`Removing` 留队；Remove 需要 target 为 `Ready`，否则返回 `STATUS_NOT_FOUND`
- 该 target 的 `TargetRemovedPending` 为 1 时，`CREATE_DISK` 返回 `STATUS_DELETE_PENDING`，只影响这一块盘
- 建盘成功后由 `YumeDiskSCSI` 通知总线变化
- `ReadOnly != 0` 时，对系统暴露为只读盘；只读写保护只在 `SCSI` 生效，不在 `AppKernel` 和业务层并行决策

### 删除磁盘

输入：

- 指定 `TargetId`，或删除全部

行为：

- 立即将目标盘标记为 not present
- 取消该盘 pending slots
- 失败完成该盘 pending READ/WRITE SRB
- 通知系统总线变化

删盘按物理热拔出的激进策略处理，不等待文件系统完成卸载。

写路径的收尾不一定是同步的：已经占好 `WRITE_BATCH` 槽、payload 正在锁外拷入
App 缓冲的排水片段仍持有该写请求和批对象的引用。删除、弹出之后的
`TargetRemoved`/移除，以及 abort，只把请求和批从队列摘走并写好最终状态，
完成推迟到最后一个排水片段（`YdDataSweepTarget` 和
`YdDataClose` 都遵守这条规则）。`START STOP UNIT` 弹出本身不走
这条摘队路径，它先按水位等待 ACK。因此 `RemoveDisk` 返回、甚至
`TargetRemoved` 事件已经交付时，仍可能有少量 WRITE SRB 或写槽 owner 尚未完成；
App 在这些 completion 到达之前不能复用它投出的 `WRITE_BATCH` 输出缓冲。

### 系统弹出与 staging 接管

系统侧（资源管理器“弹出”、设备管理器、`IOCTL_STORAGE_EJECT_MEDIA`）把弹出翻译成 `START STOP UNIT(LoEj=1)`。弹出是生命周期队列里的两段作业；受理时队列非空直接返回 `SRB_STATUS_BUSY`，由系统重试，队列为空才入队。驱动按下面顺序处理：

1. 受理先按 target 状态收口：`Empty` 且有未消费的 `TargetRemoved` → 直接成功；`Empty` 且无 → `STATUS_DEVICE_NOT_CONNECTED`；`Removing`（此时队列非空）→ `SRB_STATUS_BUSY`。
2. 第一段由控制器做状态转移：标记该 target 处于弹出等待（`EjectPending`），取当前弹出 attempt 与 flush 水位。之后的新写一律返回 `SRB_STATUS_ERROR` + sense `ABORTED COMMAND`；不用 `NO_DEVICE` 或 `BUSY`，避免 classpnp 摘掉设备或重试。
3. 第二段由 flush worker 按水位排空在途写：批量写看 `EventId`，直写看 `DirectSeq`，两者来自同一个计数器 `NextEventId`；只等编号不大于水位的写结算，水位之后到达的写属于下一次 flush，不阻塞本次弹出。排水位最多等 5 秒，超时按弹出失败完成 SRB，设备保留，不进入接管。
4. 排空后通过会话级事件通道交付 `StopPending`，请求应用把 staging 里“已 ack、未提交”的记录移入介质自己的缓冲；记录带 `TargetId`，事件的 `Flags` 携带当前弹出 attempt。
5. 应用在 3 秒内回 `AdoptStagingAck`，并在 `Reserved` 中回显该 attempt；应用侧接管（把 staging 记录和介质取到自己手里）的等待上限是 2 秒，其余 1 秒留给 100 ms 事件轮询和 ack 传输。可能阻塞的写回在 ack 之后执行，不占这段预算。
6. 驱动只接受当前 attempt 的 ack；旧 attempt 的迟到 ack 不改变弹出状态。
7. `Status == 0` 时完成弹出 SRB，系统随后移除 unit；成功后 `EjectPending` 保留到 target 被移除或重置，期间新写继续被拒绝。没有 ack、超时或 `Status != 0` 时按弹出失败完成 SRB，设备保留，应用状态不变。失败时驱动撤掉还没交付的 `StopPending`、清 `EjectPending`，下一次弹出可以重走。

会话关闭（`RemoveAllDisks | SessionClose`）排在等待 ack 的弹出后面时，这是预期顺序：弹出仍然跑完自己的预算（最多 5 秒排水 + 3 秒 ack）后失败，然后 `RemoveAll` 执行、会话关闭；关闭命令在受理时已经把挂起的事件提交以 `STATUS_CANCELLED` 完成，应用不会再回 ack。驱动不为这个顺序做提前中止或其他兜底，关闭耗时因此包含一次弹出预算。

`NO_FLUSH=1`（CDB byte4 bit2）或 `IMMED=1`（byte1 bit0）时，驱动不进入排空和接管，直接成功完成 SRB；`EjectPending` 仍然置位，并保留到 target 被系统移除或重置。

`LoEj=0` 时（未置 `NO_FLUSH` / `IMMED`）：`Start=1` 直接成功；`Start=0` 按停转处理，提交一次 flush 作业（不进入弹出接管），按 flush 的 30 秒预算完成。

应用侧的 `Syncing` / `Invalid` / `disk-cache-busy` 处理见 [tauri-client 网络实现](../../projects/tauri-client/network.md) 与 [rust-cli 网络实现](../../projects/rust-cli/network.md)。

### 应用侧拔出与系统弹出：两个拆除入口

拆除一块盘只有一套实现：在盘锁内 `take` 出介质和 staging 记录，接管与析构都在锁外。入口的区别只在 staging 里“已 ack、未提交”记录的去向：

- **系统弹出 / `TargetRemoved`（接管）**：`START STOP UNIT(LoEj=1)` 走上一节的排空与 `StopPending` 流程，应用把记录交给介质的独立缓冲后回 `AdoptStagingAck`；`TargetRemoved` 没有驱动在等 ack，应用先接管再删盘。两条路径都不丢已 ack 写：接管成功后写回由介质负责，`RawFileMedia` 的接管会 `FlushViewOfFile` + `sync_all`。
- **应用侧拔出 / 删除（默认接管）**：用户在宿主里卸载或删除本机盘时，走与关闭相同的拆除入口，先把 staging 记录交给介质再析构。本机盘不会因为宿主动作丢掉已 ack、未提交的写。
- **网络盘冷拔（显式丢弃）**：用户拔出一块网络盘并在数据损坏确认框里确认后，宿主走显式的 cold-eject 入口。staging 里已 ack、未提交的记录和介质自己的 pending cache 一起丢弃，不再尝试写回远端；宿主记录被丢弃的片段数。这是唯一允许不接管 staging 的拆除路径，普通删盘、系统弹出和关闭都不使用它。

`AdoptStagingAck` 的 `Status == 0` 只表示应用已经接管记录。接管路径先回 ack、再执行可能阻塞的 `adopt_pending` 写回；因此 ack 里的 `remaining` 是回 ack 那一刻还没写完的条数，不等于写回结束后的结果。

### 系统移除与 TargetRemoved 交付

系统移除（PnP / `ScsiUnitRemove`）不再使用每盘事件槽。驱动在会话级事件通道里投递一条带 `TargetId` 的 `TargetRemoved` 记录，并置该 target 的 `TargetRemovedPending`；应用处理完这条记录、再次投递事件槽时清零（下一次提交就是消费确认，写进应用缓冲不算）。该位为 1 时，对该 target 的 `CREATE_DISK` 返回 `STATUS_DELETE_PENDING`，只影响该 target；应用消费记录后才能重新建盘。关闭与适配器卸载时，挂起的事件提交以 `STATUS_CANCELLED` 完成，未交付记录被丢弃，`TargetRemovedPending` 清零。

系统移除（尤其成功弹出后端口对 unit 的移除）可能在应用已经建好新盘之后才送到驱动；target 只有编号、没有实例号，这次移除会按编号作用到当前实例。因此应用不应在系统移除后立刻复用同一 target，下一次建盘应换一个 target；`test system-eject-200` 按 8 个 target 轮转来避开这个窗口。

## 系统读盘流程

前置分支：该 target 有映射视图（可写文件盘）且 media worker 已就绪时，READ 直接进本盘媒体队列，由 worker 从视图拷进 SRB 缓冲并完成 SRB，不经过 `AppKernel`；没有映射视图、请求超过 adapter 最大传输长度、或者 worker 还没就绪时，走下面的批量流程。这条分支不改变 ack 语义：它没有 ack 往返，SRB 在拷贝完成时结束。

1. 系统向 `YumeDiskSCSI` 发出 READ
2. `YumeDiskSCSI` 为该请求分配 `eventId`
3. `YumeDiskSCSI` 把该请求填入一个已投出的 `READ_BATCH` 槽
4. `YumeDiskKMDF` 完成 App 的 `READ_BATCH`
5. 宿主读视图读取数据
6. `AppKernel` 把数据写进该槽的载荷区，下一次投批时在 `READ_BATCH_ACK` 里回送这笔读
7. `YumeDiskSCSI` 结算 ack、从载荷区复制数据、完成原始 READ SRB；同一条 `READ_BATCH` 同时投出下一批槽

## 系统写盘流程

前置分支：该 target 有映射视图（可写文件盘）且 media worker 已就绪、盘不是只读、没有处在弹出等待或 reset 暂停时，WRITE 直接进本盘媒体队列，由 worker 把 SRB 缓冲拷进视图并完成 SRB，不经过 `AppKernel`；弹出等待期间的新写被拒绝，reset 暂停期间的写也被拒绝；没有映射视图、请求超过 adapter 最大传输长度、或者 worker 还没就绪时，走下面的批量流程。这条分支不改变 ack 语义：它没有 ack 往返，SRB 在拷贝完成时结束。

1. 系统向 `YumeDiskSCSI` 发出 WRITE
2. `YumeDiskSCSI` 为原始 WRITE 分配 `eventId`
3. `YumeDiskSCSI` 按 write slot capacity 拆出 `seq/totalSeq`
4. `YumeDiskSCSI` 把 fragment 填入已投出的 `WRITE_BATCH` 槽
5. `YumeDiskKMDF` 完成 App 的 `WRITE_BATCH`
6. 宿主暂存当前 fragment
7. `AppKernel` 在下一批 `WRITE_BATCH` 里携带 ack，确认一个或多个 `eventId + seq range`
8. `YumeDiskSCSI` 用 bitmap 落账，全部 fragment 确认且没有锁外排水片段 / DIRECT 拷贝后完成原始 WRITE SRB

排水片段在锁外把 SRB 数据拷进 App 的 WRITE_BATCH 输出缓冲，并为此持有一份
请求引用。原始 WRITE SRB 只有在所有 fragment 都 ack、且没有任何排水片段或
DIRECT ACK 拷贝仍在读它的缓冲之后才完成；因此正常路径下它可能在最后一次 ack
处理完之后、由最后一个排水片段完成。

## flush 与落盘边界

设备写缓存的声明方式与系统侧、应用侧的保证边界见 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)。`SYNCHRONIZE CACHE` / `SRB_FUNCTION_FLUSH` 只保证一件事：该 target 在入队水位之前接收的写全部结算——批量写等到应用 ack，直写等到 worker 把数据拷进介质视图并完成 SRB。持续写入不会把一次 flush 拖到超时，水位之后到达的写给下一次 flush。这里的“直写等 worker 拷贝完成”只描述 flush 水位；reset/abort 还要等已开始的 DIRECT ACK 锁外拷贝，见上面的取消模型。

文件盘的映射页写回不发生在 flush 里。`RawFileMedia` 在宿主接管 staging（`adopt_pending`）和 `Drop`（宿主退出或删盘）时执行 `FlushViewOfFile` + `File::sync_all`。系统弹出路径先回 `AdoptStagingAck` 再执行 `adopt_pending`：写回失败只能记日志，不能把已经发出的成功 ack 改判为失败，因为记录的所有权已经转移给介质。非 ack 路径（`TargetRemoved`）同步执行接管，失败时记录原样放回 staging，随后删盘入口再接管；这条路径没有驱动在等 ack，不存在“保留设备”的语义。只有安全删除（资源管理器弹出、托盘安全删除硬件）接管 staging；关闭、应用侧拔出/删除、失效清理和确认后的退出都按 Discard 丢弃 staging 记录和介质 pending cache，失败只记日志。

按 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)，写 ack 之后这些写在应用缓存、远端和物理介质上的最终结果由应用负责；驱动不追远端，也不检查应用是否真正落盘。

安全删除的定义与三层保证的边界见 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)；本节只保留 flush 水位和落盘边界。

## ACK 语义

- 读侧 ack 与投槽合并在同一条 `READ_BATCH`：读数据跟着上一批的 ack 回来，本批同时投出新槽
- 写侧 ack 合并在下一批 `WRITE_BATCH` 里；独立的 `WRITE_ACK_BATCH` 命令已删除
- 系统侧取消只追到 `SCSI`；`App` 只需要继续按正常路径回 ACK
- `SCSI` 在 ACK 到达时再判断对应系统请求是否仍存在
- 单条 ack 找不到 `eventId`：若 `EventId` 在该 target 已发出的事件范围内，表示事件存在过、现已消失（remove/close/cleanup 等），结果用 `AckGoneBitmap` 标为 gone，`App` 回滚/丢弃该事件的 staging；范围外才是协议错误，计入 `AckFailureCount` / `AckFailureStatus`
- reset/abort 在本虚拟设备上是 no-op：命令直接成功，不取消在途数据；真正丢掉的写只能来自 remove/close/cleanup
- 单个 range 失败不导致整条控制命令失败
- 重复 ACK、越界 ACK、未投递 seq ACK 必须被显式识别，便于定位 App 侧错误或取消竞态

### ACK 中的宿主指针

ACK 里的地址字段由应用填写，驱动不校验，也不判断它属于哪个地址空间。

- 批头的 `KernelVa` / `Capacity` 由 KMDF slot proxy 用
  `WdfRequestRetrieveOutputBuffer` 填成 METHOD_OUT_DIRECT 输出缓冲的系统映射；应用在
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

- 系统侧 `Cancel / Reset / Remove / SessionClose` 只追到 `SCSI` request completion
- `SCSI` 负责取消或失败完成原始系统 `READ/WRITE SRB`，并清理自己的 pending / issued request 状态
- 已经发给 App 的 posted slot 不要求同步追回；App 可以继续按正常路径在 `READ_BATCH` / `WRITE_BATCH` 里回 ACK
- 当 App 的 ACK 晚到时，由 `SCSI` 再判断原始系统请求是否还存在
- 如果原始请求已不存在，`SCSI` 只把这次 ACK 当作 stale、cancelled 或 not found 处理，不重新拉起系统取消链路，也不把整盘判死
- App 发 `CANCEL_SLOT` 只 retire 对应批的 owner，不完成已经发给系统的 SRB；这些 SRB 由后续 ack 结算，或者在 remove/close sweep 中统一完成

reset / abort 的等待边界比“摘队列”更宽：

- reset/abort 的媒体队列取消只摘除 `Started == FALSE` 的请求，由取消路径在锁外按
  `STATUS_CANCELLED` 完成；已 `Started` 的请求不摘除，由媒体 worker 跑完。worker 在
  `TargetLock` 内复查 `Aborted` / `ResetPaused`，命中就跳过介质访问并按取消完成。
- `YdStateBeginReset` 先置该 target 的 `ResetPaused`，之后新的批量写和直写都被拒绝。
  `HwStartIo` 在 DISPATCH 不能阻塞，需要等锁外拷贝时把 reset SRB 保持 pending，交给
  PASSIVE 的 flush worker。
- flush worker 的 reset 屏障等该 target 的 `Data.Drains`、`Data.Copies` 和
  `Media.Pending` 归零，然后清除 `ResetPaused`。等待没有 deadline；推进方是排水片段、
  DIRECT ACK 拷贝和媒体 worker 自己的完成点。
- 批量写槽的 payload 拷贝写的是 App 输出缓冲，也计入 `Data.Drains`，所以屏障会一起等。
  已摘除的写请求和 `InFlight != 0` 的写批由最后一个排水片段按 reset 写好的
  `FinalStatus` 完成。

abort/reset SRB 的入口判定比上述等待更早：除 `SRB_FUNCTION_RESET_BUS` 例外、始终按总线级处理外，其余 abort/reset 必须携带合法的 BTL8 target 地址；地址缺失或非法时按 `SRB_STATUS_INVALID_REQUEST` 完成，不取消任何 target 的排队写。“无地址”既不等于 target 0，也不等于总线 reset。

读路径语义：

- `READ_BATCH` 里的 ack 到达时，如果 `EventId` 已不存在，`SCSI` 可以直接返回 `STATUS_NOT_FOUND` 或 `STATUS_CANCELLED`
- 这类 late read ACK 只影响该事件本身，不影响后续读

写路径语义：

- `WRITE_BATCH` 携带的 ack 到达时，`SCSI` 对每个 range 独立判断是否仍然有效
- stale / cancelled range 只在 batch result 中逐项返回失败，不让整条 batch 控制命令崩掉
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
  -> RemoveAllDisks | SessionClose
  -> DrainInFlightSlotAndPending
       -> 结清且 detach 成功:
            CloseMiniportHandle
            Closed
       -> 结清失败（驱动 bug）:
            所有构建都永久阻塞（硬挂），state 停在 Closing
```

进入 `Closed` 后，该 file object 的后续 IOCTL 直接失败，不允许用新的 heartbeat 或 slot 把 session 救活。

### READ 状态机

```text
SystemReadSrb
  -> AllocateEventId
  -> Data.PendingReadList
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
  -> AllocateEventId
  -> SplitIntoSeqFragments
  -> Data.PendingWriteList
  -> fill posted WRITE_BATCH slots
  -> WRITE_BATCH ack ranges
  -> AckBitmap
  -> SrbCompleted when all seq acked and DrainFragments / DirectCopiesPending are zero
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

1. 标记目标盘 `Lifecycle = Removing`（`Configured = FALSE`）
2. 从 per-target pending 表中摘除相关 READ/WRITE 请求并写好最终状态
3. 取消或完成 `InFlight == 0` 的 posted slot；`InFlight != 0` 的写批交给排水片段收摊
4. 完成不再被排水片段或 DIRECT ACK 拷贝引用的 pending SRB，其余只转移所有权
5. 通知 Storport 总线变化

session close 必须覆盖全部 target。KMDF 持有的 miniport handle 有两条出口：

- 全部 target 的 in-flight slot 与 pending slot 结清，detach 成功：关闭 miniport handle，并解除文件对象引用。
- 结清失败：所有构建都阻塞在关闭路径，表现为硬挂。不存在“放弃句柄、保留请求和缓冲”的 abandon 路径。

## 错误处理

### 会话丢失

- 删除全部盘
- 取消全部 pending slot
- 失败完成全部 pending SRB
- 关闭 miniport handle 并解除文件对象引用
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
