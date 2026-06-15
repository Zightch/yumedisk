# 并发与锁

## 定位

本文档定义驱动 / App 协议实现中的锁边界、禁止项、`YumeDiskKMDF` 同步模型和 `YumeDiskSCSI` 同步模型。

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
  -> 修改计数、bitmap、state、generation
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
- 在锁内读取当前 session id、state、generation
- 在锁内把需要完成的对象移动到本地 list

## YumeDiskKMDF

至少维护以下同步对象：

- 全局 active session open 锁
- file-bound session 生命周期锁
- miniport handle / file object / device object 生命周期引用
- in-flight async slot transport 引用
- watchdog timer 状态

当前锁类型边界：

- `OpenLock` 使用 `WDFSPINLOCK`，只保护 `OpenCount/OpenFileObject`
- `SessionLock` 使用 `WDFWAITLOCK`，只用于 open、heartbeat、cleanup、watchdog、close miniport handle 等低频生命周期路径
- `PendingSlotCount` 和 `InFlightRequestCount` 使用 interlocked 计数，cleanup/watchdog 用 `KEVENT` drain

`SessionLock` 不得成为 `POST_READ_SLOT` / `POST_WRITE_SLOT` 的高频准入锁。数据面准入应采用原子 state/generation + pending ref：

```text
read active state/generation
InterlockedIncrement(PendingSlotCount)
read active state/generation again
if changed:
    InterlockedDecrement(PendingSlotCount)
    fail request
```

cleanup/watchdog 顺序：

```text
lock SessionLock
state = Closing
unlock

wake transport runtime
send RemoveAllDisks | SessionClose
wait PendingSlotCount == 0

lock SessionLock
close miniport handle
state = Closed/Locked
unlock
```

不能持有 `SessionLock` 等待 `PendingSlotZeroEvent`，否则 slot completion 和 cleanup 容易形成等待环。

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
- 每个 disk buffer 指针保护锁：`KSPIN_LOCK`
- `NextEventId` 的 interlocked counter 或专用锁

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
pop posted write slot
seq = NextIssueSeq++
unlock

copy SRB fragment to App write slot
complete slot SRB
free slot object
```

### READ_ACK

```text
lock ReadQueueLock
find request by EventId
remove request from pending list
update counters
unlock

validate data length / KernelVa
copy App buffer to original SRB
complete original READ SRB
free request
```

### WRITE_ACK_BATCH

```text
for each range:
    lock WriteQueueLock
    find write request
    check seq bounds / duplicate bitmap
    set ack bits
    if request complete or failed:
        remove from pending
        move request to local deferred completion list
    unlock

write batch result outside lock
complete WRITE_ACK_BATCH ioctl SRB outside lock
complete deferred original WRITE SRB outside lock
```

### remove / cleanup

```text
lock target read/write locks
move all pending requests and posted slots to local lists
reset queue counters/state
unlock

complete all local SRBs
complete all local slot SRBs
free all local objects
notify bus change
```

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
