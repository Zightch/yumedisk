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
- late `READ_BATCH` ack / `WRITE_ACK_BATCH` 到达后，由 `SCSI` 判断对应系统请求是否已经取消或不存在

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
2. flush worker 按 event-id 水位排空在途写：只等 `EventId` 不大于水位的写被应用 ack；水位之后到达的写属于下一次 flush，不阻塞本次弹出。排水位最多等 5 秒，超时按弹出失败完成 SRB，设备保留，不进入接管。
3. 排空后通过盘级事件槽交付 `StopPending`，请求应用把 staging 里“已 ack、未提交”的记录移入介质自己的缓冲。
4. 应用在 3 秒内回 `AdoptStagingAck`；应用侧接管等待上限 2 秒，留出 ack 的传输时间。
5. `Status == 0` 时完成弹出 SRB，系统随后移除 unit；没有 ack、超时或 `Status != 0` 时按弹出失败完成 SRB，设备保留，应用状态不变。失败时驱动撤掉还没交付的 `StopPending`、清 `EjectPending`，下一次弹出可以重走。

`NO_FLUSH=1`（CDB byte4 bit2）或 `IMMED=1`（byte1 bit0）时，驱动不进入排空和接管，直接成功完成 SRB；`EjectPending` 仍然置位，由系统随后的移除完成流程。

应用侧对两种弹出路径的处理固定为：

- 系统弹出成功后，应用释放对应 target。内存盘的介质收回 runtime；文件盘关闭介质并回到未挂载；网络盘把接管记录和 cache 脏块停泊在介质上，卡片进入 `Syncing`（同步中），排空后回到未挂载。
- 接管成功但 ack 没送到驱动时，应用先释放 target，再把盘标成不可用：网络盘把介质停泊在 runtime 上进入 `Syncing`，其它盘进入 `Invalid`。驱动按失败处理并保留设备，新写不会落回同一 offset。
- 应用主动“停止”或拔出属于冷拔：不等待 cache 写回远端。网络盘在 cache 有未刷写数据时先返回 `disk-cache-busy`，用户确认后才丢弃剩余数据；逻辑 session 保持，只卸载 Windows 挂载。
- 只读网络盘没有可接管记录，空接管按成功处理，不出现接管失败。

## 系统读盘流程

1. 系统向 `YumeDiskSCSI` 发出 READ
2. `YumeDiskSCSI` 为该请求分配 `eventId`
3. `YumeDiskSCSI` 把该请求填入一个已投出的 `READ_BATCH` 槽
4. `YumeDiskKMDF` 完成 App 的 `READ_BATCH`
5. 宿主读视图读取数据
6. `AppKernel` 把数据写进该槽的载荷区，下一次投批时在 `READ_BATCH_ACK` 里回送这笔读
7. `YumeDiskSCSI` 结算 ack、从载荷区复制数据、完成原始 READ SRB；同一条 `READ_BATCH` 同时投出下一批槽

## 系统写盘流程

1. 系统向 `YumeDiskSCSI` 发出 WRITE
2. `YumeDiskSCSI` 为原始 WRITE 分配 `eventId`
3. `YumeDiskSCSI` 按 write slot capacity 拆出 `seq/totalSeq`
4. `YumeDiskSCSI` 把 fragment 填入已投出的 `WRITE_BATCH` 槽
5. `YumeDiskKMDF` 完成 App 的 `WRITE_BATCH`
6. 宿主暂存当前 fragment
7. `AppKernel` 在下一批 `WRITE_BATCH` 里携带 ack，或通过独立 `WRITE_ACK_BATCH` 确认一个或多个 `eventId + seq range`
8. `YumeDiskSCSI` 用 bitmap 落账，全部 fragment 确认后完成原始 WRITE SRB

## ACK 语义

- 读侧 ack 与投槽合并在同一条 `READ_BATCH`：读数据跟着上一批的 ack 回来，本批同时投出新槽
- 写侧 ack 可以合并在下一批 `WRITE_BATCH` 里，也可以走独立的 `WRITE_ACK_BATCH`
- 系统侧取消只追到 `SCSI`；`App` 只需要继续按正常路径回 ACK
- `SCSI` 在 ACK 到达时再判断对应系统请求是否仍存在
- 单个 ACK range 找不到 `eventId` 时，返回该 range 的失败结果，例如 `STATUS_NOT_FOUND`
- 单个 range 失败不导致整条控制命令失败
- 重复 ACK、越界 ACK、未投递 seq ACK 必须被显式识别，便于定位 App 侧错误或取消竞态

## 取消模型

取消只在 `YumeDiskSCSI` 处理，不额外实现一套“系统取消一路追到 App，再由 App 回取消 ACK”的全链路复杂取消协议。

固定如下：

- 系统侧 `Cancel / Reset / Remove / SessionClose` 只追到 `SCSI` request completion
- `SCSI` 负责取消或失败完成原始系统 `READ/WRITE SRB`，并清理自己的 pending / issued request 状态
- 已经发给 App 的 posted slot 不要求同步追回；App 可以继续按正常路径在 `READ_BATCH` / `WRITE_BATCH` 或 `WRITE_ACK_BATCH` 里回 ACK
- 当 App 的 ACK 晚到时，由 `SCSI` 再判断原始系统请求是否还存在
- 如果原始请求已不存在，`SCSI` 只把这次 ACK 当作 stale、cancelled 或 not found 处理，不重新拉起系统取消链路，也不把整盘判死

读路径语义：

- `READ_BATCH` 里的 ack 到达时，如果 `EventId` 已不存在，`SCSI` 可以直接返回 `STATUS_NOT_FOUND` 或 `STATUS_CANCELLED`
- 这类 late read ACK 只影响该事件本身，不影响后续读

写路径语义：

- `WRITE_ACK_BATCH` 到达时，`SCSI` 对每个 range 独立判断是否仍然有效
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
  -> DrainInFlightSlotIo
  -> CloseMiniportHandle
ClosedLocked
```

进入 `ClosedLocked` 后，该 file object 的后续 IOCTL 直接失败，不允许用新的 heartbeat 或 slot 把 session 救活。

### READ 状态机

```text
SystemReadSrb
  -> AllocateEventId
  -> PendingReadsByEventId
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
  -> PendingWritesByEventId
  -> CompletePostedWriteSlotsToApp
  -> WRITE_ACK_BATCH ranges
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
- 关闭 miniport handle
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

### WRITE_ACK_BATCH 错误

- 单个 range 错误记录到 batch result
- stale / cancelled ACK 可返回 `STATUS_NOT_FOUND` 或 `STATUS_CANCELLED`
- 不因为单个 ACK range 失败让整条控制命令失败

## 验证方式

在多盘方案下，核心验证项固定为：

- `READ_BATCH` 可以完成系统 probe read 和 steady-state read
- `WRITE_BATCH` / `WRITE_ACK_BATCH` 可以完成顺序和并发 write
- `Q1T1 / Q8 / Q32` 不出现 100% 无读写假死
- `Ctrl+C`、`RemoveAllDisks`、App 退出和 heartbeat 超时都能清理 pending slot 与 pending SRB
- 多盘并发时不出现 adapter 级全局队列串扰
- 热路径日志关闭后再采集吞吐和 CPU 数据
