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

### 系统弹出与 staging 接管

系统侧（资源管理器“弹出”、设备管理器、`IOCTL_STORAGE_EJECT_MEDIA`）把弹出翻译成 `START STOP UNIT(LoEj=1)`。驱动按下面顺序处理：

1. 标记该 target 处于弹出等待（`EjectPending`），之后的新写一律返回 `SRB_STATUS_ERROR` + sense `ABORTED COMMAND`；不用 `NO_DEVICE` 或 `BUSY`，避免 classpnp 摘掉设备或重试。
2. flush worker 按编号水位排空在途写：批量写看 `EventId`，直写看 `DirectSeq`，两者来自同一个计数器 `NextEventId`；只等编号不大于水位的写结算，水位之后到达的写属于下一次 flush，不阻塞本次弹出。排水位最多等 5 秒，超时按弹出失败完成 SRB，设备保留，不进入接管。
3. 排空后通过盘级事件槽交付 `StopPending`，请求应用把 staging 里“已 ack、未提交”的记录移入介质自己的缓冲；事件携带当前弹出 attempt。
4. 应用在 3 秒内回 `AdoptStagingAck`，并在 `Reserved` 中回显该 attempt；应用侧接管等待上限 2 秒，留出 ack 的传输时间。
5. 驱动只接受当前 attempt 的 ack；旧 attempt 的迟到 ack 不改变弹出状态。
6. `Status == 0` 时完成弹出 SRB，系统随后移除 unit；没有 ack、超时或 `Status != 0` 时按弹出失败完成 SRB，设备保留，应用状态不变。失败时驱动撤掉还没交付的 `StopPending`、清 `EjectPending`，下一次弹出可以重走。

`NO_FLUSH=1`（CDB byte4 bit2）或 `IMMED=1`（byte1 bit0）时，驱动不进入排空和接管，直接成功完成 SRB；`EjectPending` 仍然置位，由系统随后的移除完成流程。

应用侧的 `Syncing` / `Invalid` / `disk-cache-busy` 处理见 [tauri-client 网络实现](../../projects/tauri-client/network.md) 与 [rust-cli 网络实现](../../projects/rust-cli/network.md)。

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

前置分支：该 target 有映射视图（可写文件盘）且 media worker 已就绪、盘不是只读、没有处在弹出等待或 reset 暂停时，WRITE 直接进本盘媒体队列，由 worker 把 SRB 缓冲拷进视图并完成 SRB，不经过 `AppKernel`；没有映射视图、请求超过 adapter 最大传输长度、或者 worker 还没就绪时，走下面的批量流程。这条分支不改变 ack 语义：它没有 ack 往返，SRB 在拷贝完成时结束。

1. 系统向 `YumeDiskSCSI` 发出 WRITE
2. `YumeDiskSCSI` 为原始 WRITE 分配 `eventId`
3. `YumeDiskSCSI` 按 write slot capacity 拆出 `seq/totalSeq`
4. `YumeDiskSCSI` 把 fragment 填入已投出的 `WRITE_BATCH` 槽
5. `YumeDiskKMDF` 完成 App 的 `WRITE_BATCH`
6. 宿主暂存当前 fragment
7. `AppKernel` 在下一批 `WRITE_BATCH` 里携带 ack，确认一个或多个 `eventId + seq range`
8. `YumeDiskSCSI` 用 bitmap 落账，全部 fragment 确认后完成原始 WRITE SRB

## flush 与落盘边界

设备向系统声明 `WCE = 0`（`MODE SENSE(0x08)`），并拒绝 `MODE SELECT` 重新打开写缓存。`SYNCHRONIZE CACHE` / `SRB_FUNCTION_FLUSH` 只保证一件事：该 target 在入队水位之前接收的写全部结算——批量写等到应用 ack，直写等到 worker 把数据拷进介质视图并完成 SRB。持续写入不会把一次 flush 拖到超时，水位之后到达的写给下一次 flush。这里的“直写等 worker 拷贝完成”只描述 flush 水位；reset/abort 还要等已开始的 DIRECT ACK 锁外拷贝，见上面的取消模型。

文件盘的映射页写回不发生在 flush 里。`RawFileMedia` 在宿主接管 staging（`adopt_pending`）和 `Drop`（宿主退出或删盘）时执行 `FlushViewOfFile` + `File::sync_all`。`adopt_pending` 的写回失败会向上返回错误，宿主不会回成功的 `AdoptStagingAck`，驱动按弹出失败处理、设备保留。

按 [architecture 的职责分层](./architecture.md#系统侧与应用侧的职责分层)，写 ack 之后这些写在应用缓存、远端和物理介质上的最终结果由应用负责；驱动不追远端，也不检查应用是否真正落盘。

安全删除在本项目里的定义是：系统侧把已经产生的写全部交给应用，应用对每一笔写完成 ack；之后这些写在应用缓存、远端和物理介质上的最终结果由应用决定。它不是“数据已经写到远端”的承诺，也不是跨层的持久化保证。系统的保证、应用的保证和远端存储的保证是三件事，不合并成一个跨层承诺。

## ACK 语义

- 读侧 ack 与投槽合并在同一条 `READ_BATCH`：读数据跟着上一批的 ack 回来，本批同时投出新槽
- 写侧 ack 合并在下一批 `WRITE_BATCH` 里；独立的 `WRITE_ACK_BATCH` 命令已删除
- 系统侧取消只追到 `SCSI`；`App` 只需要继续按正常路径回 ACK
- `SCSI` 在 ACK 到达时再判断对应系统请求是否仍存在
- 单条 ack 找不到 `eventId` 时，该 ack 被拒绝，`AckFailureStatus` 给出第一条失败状态，例如 `STATUS_NOT_FOUND`
- 单个 range 失败不导致整条控制命令失败
- 重复 ACK、越界 ACK、未投递 seq ACK 必须被显式识别，便于定位 App 侧错误或取消竞态

### ACK 中的宿主指针

`READ_BATCH_ACK` 的 `KernelVa`、`WRITE_BATCH` ack 的 `SourceVa` / `MediaVa` 不是固定
的用户态地址，地址空间由传输路径决定：

- **KMDF slot proxy 路径**：这些字段指向 METHOD_OUT_DIRECT 输出缓冲的系统映射，是
  内核地址。应用在请求里填 0，proxy 在转发前用 `WdfRequestRetrieveOutputBuffer` 的
  结果覆盖。
- **直连控制端点**（如 `Layer2SlotProbe`）：同一字段是提交进程的用户态地址。

因此 `YumeDiskSCSI` 不能对这些字段无条件调用 `ProbeForRead` / `ProbeForWrite`。
`ProbeFor*` 只接受用户范围，会把 proxy 路径的内核地址判成
`STATUS_INVALID_USER_BUFFER`，导致所有读 / 写 ack 被拒、网络盘无法枚举分区。SCSI
侧只校验非零、长度上限和事件 / seq 范围；实际拷贝放在 `__try/__except` 中，失效
地址按 `STATUS_INVALID_USER_BUFFER` 返回，不 bugcheck。

需要用户范围校验时，由知道缓冲来源的端点（KMDF proxy 或直连端点）在替换地址之前
完成，不能放到 ack 结算里。指针属于哪种地址空间由传输路径决定，不能靠指针值判断。

## 取消模型

取消只在 `YumeDiskSCSI` 处理，不额外实现一套“系统取消一路追到 App，再由 App 回取消 ACK”的全链路复杂取消协议。

固定如下：

- 系统侧 `Cancel / Reset / Remove / SessionClose` 只追到 `SCSI` request completion
- `SCSI` 负责取消或失败完成原始系统 `READ/WRITE SRB`，并清理自己的 pending / issued request 状态
- 已经发给 App 的 posted slot 不要求同步追回；App 可以继续按正常路径在 `READ_BATCH` / `WRITE_BATCH` 里回 ACK
- 当 App 的 ACK 晚到时，由 `SCSI` 再判断原始系统请求是否还存在
- 如果原始请求已不存在，`SCSI` 只把这次 ACK 当作 stale、cancelled 或 not found 处理，不重新拉起系统取消链路，也不把整盘判死

reset / abort 的等待边界比“摘队列”更宽：

- reset/abort 的媒体队列取消只摘除 `Started == FALSE` 的请求，由取消路径在锁外完成；
  已 `Started` 的请求不摘除，只标 `Aborted`。worker 在锁页后、`CopyLock` 拷贝闸门内
  复查该标志：看到 `Aborted` 就跳过介质访问，按 `STATUS_CANCELLED` 完成。取消路径
  标完后还会再取一次 `CopyLock`，保证已经进入闸门的那一笔先结束，返回后不会再有新的
  介质拷贝。
- 已经开始的 DIRECT write ACK 可能在 App 提交者线程上做锁外介质拷贝。reset/abort
  必须等这些拷贝结束，等待范围由 reset 摘除临界区内取到的写事件水位（批量写看
  `EventId`，直写看 `DirectSeq`，共用 `NextEventId`）和 target 实例号确定：单 target
  reset 只等旧实例，总线 reset 覆盖全部 target；编号大于水位、reset 之后新接受的写
  不会拖住本次等待。
- `HwStartIo` 在 DISPATCH 不能阻塞，因此等待交给 PASSIVE 的 flush worker；整次 reset
  的所有 target 检查、每次唤醒和剩余轮询共享一个 5 秒 deadline。超时或有拷贝无法完成
  时按 reset 失败完成，不报成功。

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
  -> DrainInFlightSlotAndPending (受关闭预算约束；超时 abandon)
  -> CloseMiniportHandle
ClosedLocked
```

进入 `ClosedLocked` 后，该 file object 的后续 IOCTL 直接失败，不允许用新的 heartbeat 或 slot 把 session 救活。

### READ 状态机

```text
SystemReadSrb
  -> AllocateEventId
  -> Queue.PendingReads
  -> CompleteReadBatchToApp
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
  -> Queue.PendingWrites
  -> CompletePostedWriteSlotsToApp
  -> WRITE_BATCH ack ranges
  -> BitmapAcked
  -> SrbCompleted when all seq acked
```

异常路径：

- `SessionClose`
- `DiskRemoved`
- `Cancel`
- `FragmentFailure`
- `InvalidAck`

这些路径不能留下 pending SRB 或已经失效的 slot 引用。

## 热插拔与清理策略

删除盘的动作顺序固定：

1. 标记目标盘 `Present = FALSE`
2. 从 per-target pending 表中摘除相关 READ/WRITE 请求
3. 取消或完成相关 posted slots
4. 失败完成相关 pending SRB
5. 通知 Storport 总线变化

session close 时必须覆盖全部 target，并额外关闭 KMDF 持有的 miniport handle。

## 错误处理

### 会话丢失

- 删除全部盘
- 取消全部 pending slot
- 失败完成全部 pending SRB
- 丢弃 miniport handle 与文件对象引用，不关闭句柄、不解引用文件对象，保证当前线程返回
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
