# 并发与锁

## 定位

本文档定义驱动 / App 协议实现中的锁范围、禁止项、`YumeDiskKMDF` 同步模型和 `YumeDiskSCSI` 同步模型。
结构与等待的通用模型（聚合信号、模块实例化、控制器不阻塞）见
[`docs/projects/driver/model.md`](../../projects/driver/model.md)。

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
  -> ControlFree / YdFree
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
- 入队函数用返回值表达所有权：返回成功表示队列接管这笔 SRB，调用方不得再完成它；返回失败表示 `SrbStatus` 上已经写好最终状态。`YdHandleCdb` 按这个约定返回 `BOOLEAN`，`YdHandleExecuteScsi` 只按返回值决定是否向 Storport 上报，不回读 `SrbStatus`。
- 一笔 SRB 只允许被完成一次。重复完成会以非零状态落进 `disk` 提供程序的 Event 11，存储栈按控制器错误重试那笔请求，严重时在 `storport!RaidUnitCompleteRequest` 上蓝屏。
- 因此读/写请求的结算都在 `TargetLock` 内判定：读 fragment 用 `Issued` / `Settled` 区分可结算与已结算，写请求用 `AckedCount` / `Completed` 和 `YdWriteCanCompleteLocked` 判定完成权；重复或过期 ack 在锁内被拒绝，不会再次完成 SRB。
- 当前没有独立的调试状态查询命令。归属校验和重复完成只影响该对象的结算路径，不通过额外协议命令读出。

写请求对象用 `Queued` 表示还在 `Data.PendingWriteList` 里，用 `DrainFragments` / `DirectCopiesPending`
分别记锁外排水拷贝和 DIRECT ACK 拷贝。请求只有在 `Queued == FALSE`、两个计数都为 0、且
`AckedCount == TotalSeq`（或已经失败）时才允许完成 SRB。任一终止路径（正常 ack、失败 ack、
reset/remove）摘除请求时，若还有锁外持有者，只清 `Queued` 并保留对象，由最后一个持有者
（排水片段或 DIRECT ACK 拷贝）完成。写批的 `YD_WRITE_BATCH.InFlight` 用同样的方式覆盖
“payload 未落地”的槽。

## YumeDiskKMDF

至少维护以下同步对象：

- 设备独占打开（`WdfDeviceInitSetExclusive`）
- file-bound session 生命周期锁
- miniport handle / file object / device object 生命周期引用
- in-flight async slot transport 引用
- watchdog timer 状态

当前锁类型：

- 设备级独占由 WDF 保证，不再有单独的 open 锁
- `Session->Lock` 使用 `KSPIN_LOCK`，只保护会话状态、`SessionId` 和端点代次；关闭权由锁内一次状态选举选出，等待 drain 不在锁内进行
- `PendingSlots`、`InFlightRequests` 和 `ActiveSlots` 使用 interlocked 计数，cleanup/watchdog 用 `KEVENT` 等待归零

数据面批量协议：

- 读走 `READ_BATCH`，写走 `WRITE_BATCH`；每批对应一个 `TxId`，`CANCEL_SLOT` 按 `TxId` 取消整批。
- 写 ack 只随下一批 `WRITE_BATCH` 携带；独立 `WRITE_ACK_BATCH` 命令已删除。单个 range 失败只影响该 range。
- 事件通道是会话级的：`POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT` 在每会话上最多一个挂起提交，记录 `YUMEDISK_DISK_EVENT` 自带 `TargetId`。`StopPending` 与 `TargetRemoved` 共用这条通道；每 target 只有 `TargetRemovedPending`（系统移除投递时置位、记录被应用取走时清零），不再有 per-target 事件槽 / latch。
- 事件通道只传递固定大小的 `YUMEDISK_DISK_EVENT`，不携带 payload。

`SessionLock` 不得成为 `READ_BATCH` / `WRITE_BATCH` / `CANCEL_SLOT` / 事件通道命令的高频准入锁。数据面准入应采用原子 state + pending ref：

```text
read active state
InterlockedIncrement(PendingSlots)
InterlockedIncrement(ActiveSlots)
read active state again
if changed:
    InterlockedDecrement(PendingSlots) / InterlockedDecrement(ActiveSlots)
    fail request
```

cleanup/watchdog 关闭路径：

```text
SessionLock 内一次选举：active -> Closing
    已有 owner 时等 CloseDoneEvent（所有构建都没有超时）

锁外发送 RemoveAllDisks | SessionClose
等待 InFlightRequests == 0、PendingSlots == 0、ActiveSlots == 0
    所有构建：没有截止时间，一直等到 owner 结清

结清且 detach 成功：
    关闭 miniport handle
    state = Closed

结清失败（只可能是驱动 bug）：
    所有构建都阻塞在关闭路径，表现为硬挂；不泄漏、不放弃句柄
```

关闭路径不持有 `SessionLock`、`TargetLock` 或队列锁等待计数；等待只发生在其自己的
zero 事件上，避免与 slot completion 形成等待环。release 没有超时兜底，所有阶段一直
等到 owner 结清为止。

### 关闭契约

关闭路径的承诺、安全不变式 `I1`-`I10`、失败语义、踩坑约束和审计基线
统一写在 [关闭承诺、安全不变式与审计基线](./close-invariants.md)。这里只保留关闭状态机
摘要：

- 关闭开始后拒绝新提交；target 先停用，再结算 pending SRB 和 posted 批；会话级事件通道的挂起提交以 `CANCELLED` 完成，未交付记录被丢弃、`TargetRemovedPending` 清零。
- **所有构建**都使用无限等待：没有超时兜底、没有请求保留、没有自触发 bugcheck；
  清理真的卡死时表现为硬挂（打不开、退不掉、重启卡住、只能断电）。
- 当前没有 debug-only 断言（历史设计里的 `0xE2, 'YDCS'` sweep 残留检查未实现）；
  它只核对结果，不改变等待语义。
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

- adapter / session 状态锁：`AdapterLock`、`SessionLock`（`KSPIN_LOCK`）
- 每个 target 自己的 `TargetLock`：`KSPIN_LOCK`，保护状态表（含 `TargetRemovedPending`）、数据面四个表、媒体队列；事件通道的挂起提交是会话级对象，不在 per-target `TargetLock` 下
- `NextEventId` 的 interlocked counter

锁不嵌套：`AdapterLock`、`TargetLock`、`SessionLock` 各自独立，需要跨对象一致性时先取一次快照、放锁、再各自处理。媒体准入在 `TargetLock` 内复查 `Lifecycle`、`Configured`、`MediaBase`、`Media.WorkerReady`、`ResetPaused`，写还要复查 `ReadOnly` / `EjectPending`，并在同一临界区内用 `InterlockedIncrement64(&NextEventId)` 取 `DirectSeq`、插入该盘 `Media.Queue`，所以 flush 在同一把锁下取到的水位覆盖已经接受的直写。`ResetPaused` 由 `TargetLock` 保护；当前 reset/abort 命令直接成功，不进入取消路径，也不置位（代码保留待清理）。

### 直接媒体 SRB 的完成归属

直通 SRB 交给该盘 `Media.Queue` 之后，只允许两方完成它：

- media worker：先在 `TargetLock` 内把队头标记 `Started = TRUE`，再在锁外拷贝、完成 SRB。
- `YdMediaCancelUnstarted`：reset / abort 时在 `TargetLock` 内摘走 `Started` 仍为 `FALSE` 的请求，在锁外按调用方给定的状态完成。

两者用 `Started` 分工，同一笔 SRB 只会在其中一方完成。worker 已经标记 `Started` 的请求即使 reset 到来也由 worker 自己结算。

SCSI 处在 Storport / miniport 路径上，per-target 队列继续使用 `KSPIN_LOCK`，不改成 wait lock。优化方向是缩短锁内工作、减少锁内线性查找，而不是扩大临界区或换成等待锁。

### READ dispatch

```text
lock TargetLock
find unissued read fragment
take posted read batch slot
write read event into App buffer
mark Issued / counters
unlock

complete retired batch owner
complete original READ SRB when all fragments settled
```

### WRITE dispatch

```text
lock TargetLock
find writable request
choose the smallest posted write batch that fits the fragment
reserve a slot
seq = NextIssueSeq++
batch->InFlight++, job->DrainFragments++
unlock

copy SRB fragment to App write slot

lock TargetLock
batch->InFlight--
job->DrainFragments--
if batch idle and (full | flush | cancel):
    unlink batch, snapshot NextSlot / PendingWriteCount
if request already left PendingWrites
   and DirectCopiesPending == 0
   and DrainFragments == 0:
    this fragment owns the completion
unlock

if batch retired: complete WRITE_BATCH slot owner, free batch
if this fragment owns it: complete original WRITE SRB
```

请求留在 `PendingWriteList` 里直到所有片段都已发出且全部被 ack；排水片段通过
`DrainFragments` 阻止提前完成。reset / 拆除在 payload 落地前摘走请求时只清 `Queued`
（并保留 `FinalStatus`），由最后一个排水片段或 DIRECT ACK 拷贝完成。
`DirectCopiesPending == 0` 保证最后一个 DIRECT ACK 拷贝不会绕过还没落地的排水片段。
批的 `InFlight` 与请求的 `DrainFragments` 在同一把 `TargetLock` 内增减，收摊和完成判定
不会与 reset 的摘除交错。

### READ_BATCH ack 结算

```text
for each ack in this batch:
    lock TargetLock
    find issued fragment by EventId
    remove fragment from PendingReadList
    update counters
    unlock

    validate data length / payload address
    copy slot payload to original SRB (inside __try)
    lock TargetLock
    fail unissued siblings if this fragment failed
    when the job has no outstanding fragments: move it to the done list
    unlock

complete original READ SRBs outside the lock
```

`READ_BATCH` 在同一笔调用里先做上面这段结算，再投出本批读槽。结算过程不持有
`TargetLock`：这笔调用跑在提交线程的栈上，而完成原始 SRB 会走存储栈的完成路径。

### 写 ACK 结算

```text
for each range:
    lock TargetLock
    find write request
    check seq bounds / duplicate bitmap
    set ack bits
    if this range is direct:
        DirectCopiesPending++
    if request failed or (all seq issued and AckedCount == TotalSeq):
        if DirectCopiesPending == 0:
            leave PendingWrites (Queued = FALSE)
    if the request can complete:
        move it to the local deferred completion list
    unlock

if this range is direct:
    copy range payload to media outside the lock (inside __try)
    lock TargetLock
    DirectCopiesPending--
    if DirectCopiesPending == 0:
        leave PendingWrites
    if the request can complete:
        move it to the local deferred completion list
    unlock
    complete original WRITE SRB outside the lock

complete deferred original WRITE SRBs outside the lock
```

请求离开 `PendingWrites` 的条件与完成条件对齐：全部片段已发出、ack 齐全（或已经失败），
且没有锁外 DIRECT 拷贝在飞。flush / 弹出 / reset 的排空谓词只扫这个队列，先摘链后拷贝
会把还没进介质的写报成已排空。

### remove / cleanup

```text
lock TargetLock
retire all posted read batches
settle all pending read fragments
move all pending writes out of PendingWriteList, set FinalStatus and Queued = FALSE
    DirectCopiesPending == 0 and DrainFragments == 0:
        local completion list
    otherwise:
        leave the object for the last drain fragment / DIRECT copy
for each posted write batch:
    InFlight == 0: move to local batch list
    InFlight != 0: unlink, self-loop Link, set CancelRequested
reset queue counters/state
unlock

complete local read SRBs / read batch owners
complete local write SRBs whose counts are zero
complete detached write batch owners
notify bus change
```

事件通道由会话自己收口：关闭 / 适配器卸载时无条件以 `STATUS_CANCELLED` 完成挂起提交、丢弃未交付记录、清空 `TargetRemovedPending`，不依赖 `WdfRequestMarkCancelable`。控制器拆除聚合只收数据 / 媒体 `Terminated`，不再有事件位。

`YdDataSweepTarget` 被宿主 `RemoveDisk`、系统 `TargetRemoved` / `ScsiUnitRemove`、
abort/reset、`RemoveAllDisks` 和 adapter 卸载（`YdDataSweepAll`）共用：`InFlight != 0`
的写批和 `DirectCopiesPending != 0` / `DrainFragments != 0` 的写请求都不在摘除线程
完成，只清 `Queued` 并保留对象；最后一个排水片段或 DIRECT ACK 拷贝在锁内复查
“已离开队列且两个计数归零”后完成 SRB。因此这些路径返回时仍可能有未完成的写槽 owner
或 WRITE SRB，它们由仍在跑的那个提交线程负责完成。

adapter 卸载（`YdAdapterStop`）先停控制器、媒体 worker 和 flush worker，再
`YdDataSweepAll`；会话级事件通道的挂起提交以 `CANCELLED` 完成。宿主关闭只有在
`InFlightRequests` / `PendingSlots` /
`ActiveSlots` 都归零后才关闭 miniport 句柄；所有构建都一直等到归零。因此普通的
adapter 释放不会与仍持有 device extension 的排水线程并发。被推迟的 completion
在关闭路径里自然排空，不存在“预算超时后 abandon 并保留请求与缓冲”的路径。

### disk storage buffer

```text
lock TargetLock
oldBase = Target->MediaBase
Target->MediaBase = 0
Target->MediaSize = 0
unlock

YdMediaUnmapView(oldBase)   /* PASSIVE，拆除作业里 */
```

## 长期实现约束

- 队列摘取和状态变更在锁内
- 大数据 copy 在锁外
- SRB completion 在锁外
- App request completion 在锁外
- 请求推进采用 `drain while available`，不要只推进一个请求就等待下一次唤醒
- 多盘不能共享 adapter 级全局数据面锁或共享队列
- 如果锁内线性查找成为热点，优先增加 ready list、pending-unissued list、eventId index，不扩大锁范围
