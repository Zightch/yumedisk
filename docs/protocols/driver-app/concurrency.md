# 并发与锁

## 定位

本文档定义驱动 / App 协议实现中的锁范围、禁止项、`YumeDiskKMDF` 同步模型和 `YumeDiskSCSI` 同步模型。

## 总原则

锁设计统一采用“取走即解锁”原则：锁只保护共享状态和对象所有权转移，不包住实际工作。耗时动作必须在锁外执行。

固定流程：

```text
锁外准备
  -> 分配内存
  -> 校验不依赖共享状态的参数
  -> 计算长度、offset、seq、capacity

锁内转移状态
  -> 重新校验共享状态仍成立
  -> 从队列摘走 request / slot
  -> 修改计数、bitmap、state、实例号
  -> 必要时把对象挂到本地 deferred list
  -> 立即解锁

锁外执行重活
  -> RtlCopyMemory
  -> IoCallDriver
  -> StorPortNotification(RequestComplete)
  -> WdfRequestComplete
  -> ControlFree / DiskFree
  -> KeWaitForSingleObject / WdfTimerStop(wait=TRUE)
  -> signal event
```

## 禁止项

- 禁止在 `KSPIN_LOCK`、`WDFSPINLOCK` 内等待
- 禁止在 `KSPIN_LOCK`、`WDFSPINLOCK` 内调用 `IoCallDriver`
- 禁止在 `KSPIN_LOCK`、`WDFSPINLOCK` 内完成 SRB 或 WDFREQUEST
- 禁止在 `KSPIN_LOCK`、`WDFSPINLOCK` 内做大块 `RtlCopyMemory`
- 禁止在 `KSPIN_LOCK`、`WDFSPINLOCK` 内做可能触发复杂路径的分配/释放
- 禁止持有 `WDFWAITLOCK` 后再等待 pending slot drain 或调用同步 miniport IOCTL

允许项：

- 在锁内做链表插入/摘除
- 在锁内做小字段赋值、计数增减、bitmap 标记
- 在锁内读取当前 session id、state、target 实例号
- 在锁内把需要完成的对象移动到本地 list

## SRB 状态与队列所有权

读/写 SRB 交给队列之后，队列可能在入队函数返回之前就把它完成：

- 入队前先写 `SRB_STATUS_PENDING`，再调用入队函数。入队函数把 SRB 发布到 pending 表后会立刻排空可用槽，结算可能在同一线程上追回来。
- 入队函数用返回值表达所有权：返回成功表示队列接管这笔 SRB，调用方不得再完成它；返回失败表示 `SrbStatus` 上已经写好最终状态。`DiskHandleScsiCdb` 按这个约定返回 `BOOLEAN`，`DiskHandleExecuteScsi` 只按返回值决定是否向 Storport 上报，不回读 `SrbStatus`。
- 一笔 SRB 只允许被完成一次。重复完成会以非零状态落进 `disk` 提供程序的 Event 11，存储栈按控制器错误重试那笔请求，严重时在 `storport!RaidUnitCompleteRequest` 上蓝屏。
- 因此读/写请求对象各带一个归属签名和一个完成标志：分配时写签名，释放前清签名，`DiskCompleteReadRequest` / `DiskCompleteWriteRequest` 在动 `OutstandingFragmentCount`、`AckedCount` 之前先校验签名、再用 `InterlockedExchange` 抢完成标志。任一校验失败就计数后直接返回，不走 `DiskCompleteScsiSrb`。
- 当前没有独立的调试状态查询命令。归属校验和重复完成只影响该对象的结算路径，不通过额外协议命令读出。

写请求对象另外用 `ReferenceCount` 记所有持有者：分配时计 1，代表
`PendingWrites` 的队列所有权；每个 DIRECT ACK 锁外拷贝、每个已占写槽且 payload
未落地的排水片段各加 1。`DirectCopiesPending` 和 `DrainFragments` 分别记这两类
锁外持有者，请求只有在两个计数都为 0 时才允许完成 SRB。任一终止路径（正常
ack、失败 ack、reset/remove）摘除请求时，计数非零就只归还队列所有权引用，由
最后一个持有者完成。写批的 `YUME_WRITE_BATCH.InFlight` 用同样的方式覆盖
“payload 未落地”的槽。

## YumeDiskKMDF

至少维护以下同步对象：

- 全局 active session open 锁
- file-bound session 生命周期锁
- miniport handle / file object / device object 生命周期引用
- in-flight async slot transport 引用
- watchdog timer 状态

当前锁类型：

- `OpenLock` 使用 `WDFSPINLOCK`，只保护 `OpenCount/OpenFileObject`
- `SessionLock` 使用 `WDFWAITLOCK`，只保护低频生命周期状态读写；关闭权由原子 CAS 选出，等待 drain 不在锁内进行
- `PendingSlotCount` 和 `InFlightRequestCount` 使用 interlocked 计数，cleanup/watchdog 用 `KEVENT` 等待归零

数据面批量协议：

- 读走 `READ_BATCH`，写走 `WRITE_BATCH`；每批对应一个 `TxId`，`CANCEL_SLOT` 按 `TxId` 取消整批。
- 写 ack 只随下一批 `WRITE_BATCH` 携带；独立 `WRITE_ACK_BATCH` 命令已删除。单个 range 失败只影响该 range。
- 盘级事件槽用 `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT` 投递和提交。事件按 `EventKind` 分别 latch：`StopPending` 与 `TargetRemoved` 各自保存，`StopPending` 先交付，`TargetRemoved` 不会覆盖正在等 ack 的弹出请求。
- 事件槽只在每盘一个槽位上传递固定大小的 `YUMEDISK_DISK_EVENT`，不携带 payload。

`SessionLock` 不得成为 `READ_BATCH` / `WRITE_BATCH` / `CANCEL_SLOT` / 事件槽命令的高频准入锁。数据面准入应采用原子 state + pending ref：

```text
read active state
InterlockedIncrement(PendingSlotCount)
read active state again
if changed:
    InterlockedDecrement(PendingSlotCount)
    fail request
```

cleanup/watchdog 关闭路径：

```text
原子 CAS 切换 state：active -> Closing
    CAS 失败表示已有 owner 在关闭
    release 等到 CloseDoneEvent；debug 等一个关闭预算后返回

锁外发送 RemoveAllDisks | SessionClose
等待 InFlightRequestCount == 0 与 PendingSlotCount == 0
    debug：每个阶段有检测窗口，超时或残留即填快照并 bugcheck
    release：没有截止时间，一直等到 owner 结清

结清且 detach 成功：
    关闭 miniport handle
    state = Closed/Locked

结清失败（只可能是驱动 bug）：
    debug：bugcheck（0xE2, 'YDCF', reason, stage, snapshot）
    release：阻塞在关闭路径，表现为硬挂；不泄漏、不放弃句柄
```

关闭路径不持有 `SessionLock`、`InstanceLock` 或队列锁等待计数；等待只发生在其自己的
zero 事件上，避免与 slot completion 形成等待环。release 没有超时兜底，所有阶段一直
等到 owner 结清为止。

### 关闭契约

关闭路径的承诺、安全不变式 `I1`-`I9`、debug/release 失败语义、踩坑约束和审计基线
统一写在 [关闭承诺、安全不变式与审计基线](./close-invariants.md)。这里只保留关闭状态机
摘要：

- 关闭开始后拒绝新提交；target 先停用，再结算 pending SRB、事件槽和 posted 批。
- debug/checked 构建按阶段检测，违约时填 `CTRL_CLOSE_FAULT` 快照并 bugcheck
  （`0xE2, 'YDCF', reason, stage, snapshot`）；SCSI sweep 残留用 `0xE2, 'YDCS'`。
- release 构建使用无限等待，没有超时兜底、没有请求保留、没有自触发 bugcheck；
  清理真的卡死时表现为硬挂（打不开、退不掉、重启卡住、只能断电）。
- 写批的 `InFlight`、写请求的 `DirectCopiesPending` / `DrainFragments` 和 target
  实例号规则属于 `I2`/`I5`，具体约束见契约文档的踩坑清单。

后续 `KMDF async slot transport` 对象池也必须遵守同一规则：

- submit queue / free list 可以用 spin lock 保护链表
- enqueue / dequeue 时锁内只移动对象
- worker 从共享队列批量取一小段到本地 list 后立即解锁
- `IoCallDriver`、IRP completion 处理、`WdfRequestComplete` 和对象释放都在锁外
- 对象池满时初版直接返回 busy 给 App 重投，不在 KMDF 内无限等待池对象

## YumeDiskSCSI

至少维护以下同步对象：

- adapter / session 状态锁：`KSPIN_LOCK`
- 每个 target 自己的 `ReadQueueLock`：`KSPIN_LOCK`
- 每个 target 自己的 `WriteQueueLock`：`KSPIN_LOCK`
- 每个 target 自己的 `Media.QueueLock`：`KSPIN_LOCK`，保护该盘的媒体队列，以及队列项的 `Started` / `DirectSeq`
- 每个 disk buffer 指针保护锁：`KSPIN_LOCK`
- `NextEventId` 的 interlocked counter 或专用锁

锁顺序固定为 `InstanceLock -> WriteQueueLock -> Media.QueueLock`；`BufferLock` 保护 `MediaBase` / `MediaSize` / `SectorSize`，每次只取几个字段，不嵌套其它锁。直写入口在 `WriteQueueLock` 内复查 `EjectPending`、`DirectWritePause`、`Removing`、`Present`、`Configured`，并在同一临界区内用 `InterlockedIncrement64(&NextEventId)` 取 `DirectSeq`、插入该盘媒体队列，所以 flush 在同一把锁下取到的水位覆盖已经接受的直写。`DirectWritePause` 由 `WriteQueueLock` 保护，reset / abort 期间累加，结束后减回。

### 直接媒体 SRB 的完成归属

直通 SRB 交给该盘 `Media.Queue` 之后，只允许两方完成它：

- media worker：先在 `Media.QueueLock` 内把队头标记 `Started = TRUE`，再在锁外拷贝、完成 SRB。
- `DiskCancelQueuedMediaRequests`：reset / abort 时在 `Media.QueueLock` 内摘走 `Started` 仍为 `FALSE` 的请求，在锁外按调用方给定的状态完成。

两者用 `Started` 分工，同一笔 SRB 只会在其中一方完成。worker 已经标记 `Started` 的请求即使 reset 到来也由 worker 自己结算。

SCSI 处在 Storport / miniport 路径上，per-target queue 继续使用 `KSPIN_LOCK`，不改成 wait lock。优化方向是缩短锁内工作、减少锁内线性查找，而不是扩大临界区或换成等待锁。

### READ dispatch

```text
lock ReadQueueLock
find pending read
pop posted read slot
mark SlotIssued / counters
unlock

write read event into App buffer
complete slot SRB
free slot object
```

### WRITE dispatch

```text
lock WriteQueueLock
find writable request
reserve a posted write batch slot
seq = NextIssueSeq++
ReferenceCount++, DrainFragments++
unlock

copy SRB fragment to App write slot

lock WriteQueueLock
batch->InFlight--
DrainFragments--
if batch idle and (full | flush | cancel):
    unlink batch, snapshot NextSlot / PendingWriteCount
if request already left PendingWrites
   and DirectCopiesPending == 0
   and DrainFragments == 0:
    this fragment owns the completion
unlock

if batch retired: complete WRITE_BATCH slot owner, free batch
if this fragment owns it: complete original WRITE SRB
else: release this fragment's request reference
```

排水片段自己拿一份请求引用，所以 reset / 拆除在 payload 落地前摘走请求时也只能
归还队列所有权引用；`DirectCopiesPending == 0` 保证最后一个 DIRECT ACK 拷贝不会
绕过还没落地的排水片段。批的 `InFlight` 与请求的 `DrainFragments` 在同一把
`WriteQueueLock` 内增减，收摊和完成判定不会与 reset 的摘除交错。

### READ_BATCH ack 结算

```text
for each ack in this batch:
    lock ReadQueueLock
    find request by EventId
    remove request from pending list
    update counters
    unlock

    validate data length / payload VA
    copy slot payload to original SRB
    complete original READ SRB
    free request
```

`READ_BATCH` 在同一笔调用里先做上面这段结算，再投出本批读槽。结算过程不持有 `ReadQueueLock`：这笔调用跑在提交线程的栈上，而完成原始 SRB 会走存储栈的完成路径。

### 写 ACK 结算

```text
for each range:
    lock WriteQueueLock
    find write request
    check seq bounds / duplicate bitmap
    set ack bits
    if this range is direct:
        DirectCopiesPending++, ReferenceCount++
    if request failed or (AckedCount == TotalSeq and DirectCopiesPending == 0):
        remove from pending
        if DirectCopiesPending == 0 and DrainFragments == 0:
            move queue ownership to local deferred completion list
        else:
            release queue ownership reference
    unlock

if this range is direct:
    copy range payload to media outside lock
    lock WriteQueueLock
    DirectCopiesPending--
    if DirectCopiesPending == 0:
        untrack copy request
        if request still queued and fully acked: remove from pending
        if request already unlinked and DrainFragments == 0:
            this copy owns the completion
    unlock
    complete original WRITE SRB or release the copy reference outside lock

complete deferred original WRITE SRB outside lock
```

### remove / cleanup

```text
lock InstanceLock
lock ReadQueueLock / WriteQueueLock
move pending reads to local list
move posted read batches to local list
move pending writes to local list, set FinalStatus and Queued = FALSE
    DirectCopiesPending == 0 and DrainFragments == 0:
        local completion list
    otherwise:
        local release-ownership list
for each posted write batch:
    InFlight == 0: move to local batch list
    InFlight != 0: unlink, self-loop Link, set CancelRequested
reset queue counters/state
unlock

complete local read SRBs / read batch owners
complete local write SRBs (queue ownership)
release queue ownership for requests still held by a copy or drain fragment
complete detached write batch owners
deliver event / complete event slot
notify bus change
```

`CompletePostedBatches == TRUE`（宿主 RemoveDisk、系统 `TargetRemoved` /
`ScsiUnitRemove`、abort/reset）和 `FALSE`（`RemoveAllDisks` / adapter 卸载的
`DiskCompleteAllPending`）共用同一套摘除规则：`InFlight != 0` 的写批和
`DirectCopiesPending != 0` / `DrainFragments != 0` 的写请求都不在摘除线程完成，
只转移队列所有权；最后一个排水片段或 DIRECT ACK 拷贝在锁内复查“已离开队列且
两个计数归零”后完成 SRB。因此这两条路径返回时仍可能有未完成的写槽 owner 或
WRITE SRB，它们由仍在跑的那个提交线程负责完成。

adapter 卸载（`DiskFreeAdapterResources`）不在 kernel 里额外等待排水排空：宿主
关闭只有在 `InFlightRequestCount` / `PendingSlotCount` 都归零后才关闭 miniport
句柄；release 没有超时，一直等到归零；debug 超时填快照并 bugcheck。因此普通的
adapter 释放不会与仍持有 device extension 的排水线程并发。被推迟的 completion
在关闭路径里自然排空，不存在“预算超时后 abandon 并保留请求与缓冲”的路径。

### disk storage buffer

```text
lock BufferLock
oldBuffer = Disk->Buffer
Disk->Buffer = NULL
unlock

DiskFree(oldBuffer)
```

## 长期实现约束

- 队列摘取和状态变更在锁内
- 大数据 copy 在锁外
- SRB completion 在锁外
- App request completion 在锁外
- 请求推进采用 `drain while available`，不要只推进一个请求就等待下一次唤醒
- 多盘不能共享 adapter 级全局数据面锁或共享队列
- 如果锁内线性查找成为热点，优先增加 ready list、pending-unissued list、eventId index，不扩大锁范围
