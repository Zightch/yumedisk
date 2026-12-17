# 并发与锁

## 定位

本文档定义驱动 / App 协议实现中的锁范围、禁止项、`YumeDiskKMDF` 同步模型和 `YumeDiskSCSI` 同步模型。
结构与等待的通用模型（按盘控制路径、模块实例化、资源与等待）见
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
- 禁止持有 `WDFWAITLOCK` 后再等待 pending slot drain 或调用同步直连控制命令

允许项：

- 在锁内做链表插入/摘除
- 在锁内做小字段赋值、计数增减、bitmap 标记
- 在锁内读取当前 session id、state、盘行代次或单元状态
- 在锁内把需要完成的对象移动到本地 list

## SRB 状态与队列所有权

读/写 SRB 交给队列之后，队列可能在入队函数返回之前就把它完成：

- 入队前先写 `SRB_STATUS_PENDING`，再调用入队函数。入队函数把 SRB 发布到 pending 表后会立刻排空可用槽，结算可能在同一线程上追回来。
- 入队函数用返回值表达所有权：返回成功表示队列接管这笔 SRB，调用方不得再完成它；返回失败表示 `SrbStatus` 上已经写好最终状态。`YdHandleCdb` 按这个约定返回 `BOOLEAN`，`YdHandleExecuteScsi` 只按返回值决定是否向 Storport 上报，不回读 `SrbStatus`。
- 一笔 SRB 只允许被完成一次。重复完成会以非零状态落进 `disk` 提供程序的 Event 11，存储栈按设备错误重试那笔请求，严重时在 `storport!RaidUnitCompleteRequest` 上蓝屏。
- 因此读/写请求的结算都在 `Unit->Lock` 内判定：读 fragment 用 `Issued` / `Settled` 区分可结算与已结算，写请求用 `AckedCount` / `Completed` 和 `YdWriteMaybeCompleteLocked` 判定完成权；重复或过期 ack 在锁内被拒绝，不会再次完成 SRB。
- 当前没有独立的调试状态查询命令。归属校验和重复完成只影响该对象的结算路径，不通过额外协议命令读出。

写请求对象用 `Queued` 表示还在 `PendingWriteList` 里，用 `DrainFragments` / `DirectCopiesPending`
分别记锁外排水拷贝和 DIRECT ACK 拷贝。请求只有在 `Queued == FALSE`、两个计数都为 0、且
`AckedCount == TotalSeq`（或已经失败）时才允许完成 SRB。任一终止路径（正常 ack、失败 ack、
reset/remove）摘除请求时，若还有锁外持有者，只清 `Queued` 并保留对象，由最后一个持有者
（排水片段或 DIRECT ACK 拷贝）完成。写批的 `YD_WRITE_BATCH.InFlight` 用同样的方式覆盖
“payload 未落地”的槽。

## YumeDiskKMDF

至少维护以下同步对象：

- 单应用会话预约（`EvtFileCreate` 内显式占位，设备本身不是 exclusive）
- file-bound session 生命周期锁
- 每盘的子设备/端点/启动/监视/子设备消失事件
- in-flight async slot transport 引用
- watchdog timer 状态

当前锁类型：

- 单应用会话由 `deviceContext->Lock` 下的预约位保证，不靠 `DO_EXCLUSIVE`
- `Session->Lock` 使用 `KSPIN_LOCK`，保护会话状态、`SessionId`、盘行表、每盘弹出等待项（`UrgentStops`）和
  会话级待消费表（`EventPending`）；关闭权由锁内一次状态选举选出，等待排空不在锁内进行
- 盘行有 `SubmitRefs` 一个引用计数和完成事件；槽命令与同步控制命令都计入它，拆除路径按
  close-invariants.md §2.1 的顺序在停单元之前等它归零
- `PendingSlots`、`InFlightRequests` 使用 interlocked 计数，cleanup/watchdog
  用 `KEVENT` 等待归零

数据面批量协议：

- 读走 `READ_BATCH`，写走 `WRITE_BATCH`；每批对应建批请求头里的一个 `TxId`，`CANCEL_SLOT` 把这个值放在载荷 `SlotId` 里取消整批。
- 写 ack 只随下一批 `WRITE_BATCH` 携带；独立 `WRITE_ACK_BATCH` 命令已删除。单个 range 失败只影响该 range。
- 事件通道是会话级的：`POST_EVENT_SLOT`（只到 KMDF）在每会话上最多一个挂起提交，记录 `YUMEDISK_DISK_EVENT` 自带 `DiskHandle`；`StopRequest` 另带 `Deadline`。KMDF 侧每会话有一个挂起提交、每盘一条正在等待的弹出裁决（`UrgentStops`）和会话级待消费表 `EventPending`（固定 64 条，按 `DiskHandle` 合并）；SCSI 没有事件通道，弹出裁决由 SCSI 经 `StopRoutine` 反向回调请 KMDF 交付 `StopRequest`。不再有 per-target 事件槽 / latch。
- 事件通道只传递固定大小的 `YUMEDISK_DISK_EVENT`，不携带 payload；`POST_EVENT_SLOT` 的描述符字段由 KMDF 在锁内校验。

`SessionLock` 不得成为 `READ_BATCH` / `WRITE_BATCH` / `CANCEL_SLOT` / 事件通道命令的高频准入锁。数据面准入应采用原子 state + pending ref：

```text
read active state
InterlockedIncrement(PendingSlots)
read active state again
if changed:
    InterlockedDecrement(PendingSlots)
    fail request
```

cleanup/watchdog 关闭路径：

```text
SessionLock 内一次选举：active -> Closing
    已有 owner 时等 CloseDoneEvent（所有构建都没有超时）

锁外逐盘冷拔（每块盘的固定顺序见 close-invariants.md §2.1，这里不重复）：
    对 Starting/Configuring 盘行置 StartSettled=DEVICE_NOT_READY 并唤醒 StartEvent
    先以 CANCELLED 完成所有挂起的 PrepareReady（决定已记录为成功的保留）
    等 ControlOps 归零
    逐盘执行 §2.1 的拆除流水线；残留的 Starting/Configuring 行由 close 强制认领
    整轮结束后按会话扫活动槽表兜底
    摘会话引用、等 PollRefs 归零

以 CANCELLED 取消挂起的 POST_EVENT_SLOT 提交、清空 EventPending
撤销活动表里剩余的槽 owner（应用请求 / 监视，均 CANCELLED）
等待 InFlightRequests == 0、PendingSlots == 0
    所有构建：没有截止时间，一直等到 owner 结清

结清：
    state = Closed
结清失败（只可能是驱动 bug）：
    所有构建都阻塞在关闭路径，表现为硬挂；不泄漏、不放弃端点
```

关闭路径不持有 `SessionLock`、单元锁或队列锁等待计数；等待只发生在其自己的
zero 事件上，避免与 slot completion 形成等待环。release 没有超时兜底，所有阶段一直
等到 owner 结清为止。

### 关闭契约

关闭路径的承诺、安全不变式 `I1`-`I10`、失败语义、踩坑约束和审计基线
统一写在 [关闭承诺、安全不变式与审计基线](./close-invariants.md)。这里只保留关闭状态机
摘要：

- 关闭开始后拒绝新提交；盘行先停用，再结算 pending SRB 和 posted 批；会话级事件通道的挂起 `POST_EVENT_SLOT` 以 `CANCELLED` 取消、`EventPending` 清空，`UrgentStops` 的等待者被取消并唤醒。
- **所有构建**都使用无限等待：没有超时兜底、没有请求保留、没有自触发 bugcheck；
  清理真的卡死时表现为硬挂（打不开、退不掉、重启卡住、只能断电）。
- 当前没有 debug-only 断言（历史设计里的 `0xE2, 'YDCS'` sweep 残留检查未实现）；
  它只核对结果，不改变等待语义。
- 写批的 `InFlight`、写请求的 `DirectCopiesPending` / `DrainFragments` 和盘行 `generation`
  隔离规则属于 `I2`/`I5`，具体约束见契约文档的踩坑清单。

`KMDF async slot transport` 槽对象池遵守同一规则：

- free list 用 spin lock 保护链表
- 取用 / 归还时锁内只移动对象
- 端点调用、完成回调和 `WdfRequestComplete` 都在锁外
- 槽对象按需分配，分配失败时返回 `STATUS_INSUFFICIENT_RESOURCES`，不在 KMDF 内无限等待池对象

## YumeDiskSCSI

每块盘一个子适配器、一个单元，因此同步对象也按子适配器/单元组织：

- `Adapter->SessionLock`（`KSPIN_LOCK`）：端点闸门与关闭标志
- `Adapter->LifecycleMutex`（`KMUTEX`，PASSIVE）：Configure / Remove / PnP 拆除；KMDF 在会话锁内认领答复，SCSI 在单元锁内提交移除，锁外完成同意答复
- `Unit->Lock`（`KSPIN_LOCK`）：单元状态、几何、路径模式、视图与 rundown 计数、页请求
  队列与页写计数、读/写四个队列与计数、flush 队列、弹出/abort 标志
- `NextEventId` 的 interlocked counter（每 adapter 一个，生命周期内只增不重置）

锁不嵌套：需要跨对象一致性时先取一次快照、放锁、再各自处理。页路径准入在 `Unit->Lock`
内复查 `State` / `Mode` / 范围 / `ReadOnly` / `EjectPending`，取得 rundown、页写时递增
`PageWrites` 并插入页请求队列，锁外唤醒 worker；拷贝由 worker 在锁外完成。槽路径准入在
同一把锁内复查单元状态、在 `NextEventId` 上取 `EventId`、
插入待读/待写表或填已投批槽，所以 flush 在同一把锁下取到的水位覆盖已经接受的写。
弹出受理也在 `Unit->Lock` 内取 attempt 和水位。reset/abort 命令直接成功，不进入取消路径，
也不置位。

### 直接媒体 SRB 的完成归属

页路径的 SRB 由单元的 PASSIVE page worker 完成：`HwStartIo` 只在单元锁内准入、取得
rundown、页写时递增 `PageWrites` 并插入页请求队列，随后唤醒 worker 并返回。worker 对每笔
请求建 MDL/锁页、在锁外拷贝，结束后释放 rundown、递减页写计数，再完成 SRB。拆除路径先把
单元置 `Removing`（此后不再接受新的页请求），标记队列 Aborted、唤醒并等 worker 退出；
worker 把未执行请求以 `CANCELLED` 完成。之后拆除再等 `Reads` / `Writes` / `PageWrites`
归零，等 rundown 释放并解映射。`Reads` / `Writes` 在 job 进入 `DoneJobs`、确定不会再碰
数据面时递减，不等 SRB 完成；SRB 完成发生在计数归零之后，不参与空闲判定。同一笔页路径 SRB 只有 page worker 一个
完成者；准入失败由 `HwStartIo` 立即写状态，拆除只等 worker，不替它完成。

槽路径的 SRB 由读/写队列结算：读 fragment 的 `Settled`、写任务的 `AckedCount` /
`Completed` 与 `DrainFragments` / `DirectCopiesPending` 决定完成权；remove/close sweep
只摘链并写好最终状态，仍在锁外拷贝的片段/请求由最后一个持有者完成。

SCSI 处在 Storport / miniport 路径上，单元队列继续使用 `KSPIN_LOCK`，不改成 wait lock。
优化方向是缩短锁内工作、减少锁内线性查找，而不是扩大临界区或换成等待锁。

### READ dispatch

```text
lock Unit->Lock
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
lock Unit->Lock
find writable request
choose the smallest posted write batch that fits the fragment
reserve a slot
seq = NextIssueSeq++
batch->InFlight++, job->DrainFragments++
unlock

copy SRB fragment to App write slot

lock Unit->Lock
batch->InFlight--
job->DrainFragments--
if batch idle and (full | flush | cancel):
    unlink batch, snapshot NextSlot / PendingWriteCount
if request already left PendingWriteList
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
批的 `InFlight` 与请求的 `DrainFragments` 在同一把 `Unit->Lock` 内增减，收摊和完成判定
不会与 reset 的摘除交错。

### READ_BATCH ack 结算

```text
for each ack in this batch:
    lock Unit->Lock
    find issued fragment by EventId
    remove fragment from PendingReadList
    update counters
    unlock

    validate data length / payload address
    copy slot payload to original SRB (inside __try)
    lock Unit->Lock
    fail unissued siblings if this fragment failed
    when the job has no outstanding fragments: move it to the done list
    unlock

complete original READ SRBs outside the lock
```

`READ_BATCH` 在同一笔调用里先做上面这段结算，再投出本批读槽。结算过程不持有
`Unit->Lock`：这笔调用跑在提交线程的栈上，而完成原始 SRB 会走存储栈的完成路径。

### 写 ACK 结算

```text
for each range:
    lock Unit->Lock
    find write request
    check seq bounds / duplicate bitmap
    set ack bits
    if this range is direct:
        DirectCopiesPending++
    if request failed or (all seq issued and AckedCount == TotalSeq):
        if DirectCopiesPending == 0:
            leave PendingWriteList (Queued = FALSE)
    if the request can complete:
        move it to the local deferred completion list
    unlock

if this range is direct:
    copy range payload to media outside the lock (inside __try)
    lock Unit->Lock
    DirectCopiesPending--
    if DirectCopiesPending == 0:
        leave PendingWriteList
    if the request can complete:
        move it to the local deferred completion list
    unlock
    complete original WRITE SRB outside the lock

complete deferred original WRITE SRBs outside the lock
```

请求离开 `PendingWriteList` 的条件与完成条件对齐：全部片段已发出、ack 齐全（或已经失败），
且没有锁外 DIRECT 拷贝在飞。flush / 弹出 / reset 的排空谓词只扫这个队列，先摘链后拷贝
会把还没进介质的写报成已排空。

### remove / cleanup

```text
lock Unit->Lock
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

SCSI 没有事件通道，卸载时只需撤端点并停掉 `StopRoutine` 回调。KMDF 侧关闭时以
`STATUS_CANCELLED` 取消每会话唯一的挂起 `POST_EVENT_SLOT`（请求标记为可取消，取消回调与
关闭认领在 `Session->Lock` 内互斥），清空 `EventPending`，并取消等待中的弹出裁决
（`UrgentStops`）；没有跨模块 `Terminated` 聚合位。

单元拆除（`YdUnitTearDown` / `YdUnitStopMedia`）被宿主 `RemoveDisk`、系统移除、
`RemoveAllDisks`、弹出收尾和 adapter 卸载共用：先置单元 `Removing` 并唤醒 flush worker，
再调用读/写 sweep。`InFlight != 0` 的写批和 `DirectCopiesPending != 0` /
`DrainFragments != 0` 的写请求都不在摘除线程完成，只清 `Queued` 并保留对象；最后一个
排水片段或 DIRECT ACK 拷贝在锁内复查“已离开队列且两个计数归零”后完成 SRB。随后等
`Reads` / `Writes` / `ReadCopies` / `PageWrites` 归零，等 rundown
释放，解映射视图。因此这些路径返回时仍可能有未完成的写槽 owner 或 WRITE SRB，它们由仍在
跑的那个提交线程负责完成。

adapter 卸载（`YdAdapterStop`）第一步关端点闸门，再停 Prepare/flush worker、拆除单元；
每盘子适配器只影响自己的单元。宿主关闭只有在 `InFlightRequests` / `PendingSlots`
都归零后才结束；所有构建都一直等到归零。因此普通的 adapter 释放不会与仍持有
device extension 的拷贝线程并发。被推迟的 completion 在关闭路径里自然排空，不存在“预算
超时后 abandon 并保留请求与缓冲”的路径。

### disk storage buffer

```text
lock Unit->Lock
Unit->State = Removing
mark PageAborted, wake page worker
unlock

YdPageStop(Unit)                  /* worker 取消未执行请求并退出；PASSIVE */
YdUnitWaitDataIdle(Unit)          /* 等读/写/页写计数归零；PASSIVE */
lock Unit->Lock
oldView = Unit->View
Unit->View = { 0 }
unlock
ExWaitForRundownProtectionRelease /* 等最后一笔页请求退出 */
YdMediaUnmapView(&oldView)        /* 解映射；PASSIVE */
```

页视图只在配置成功时安装，单元停止时由拆除线程清空并解映射；没有每 I/O 的视图切换。

## 长期实现约束

- 队列摘取和状态变更在锁内
- 大数据 copy 在锁外
- SRB completion 在锁外
- App request completion 在锁外
- 请求推进采用 `drain while available`，不要只推进一个请求就等待下一次唤醒
- 多盘不能共享会话级数据面锁或共享队列；每块盘的数据面锁和队列属于它自己的单元
- 如果锁内线性查找成为热点，优先增加 ready list、pending-unissued list、eventId index，不扩大锁范围
