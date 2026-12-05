# YumeDiskSCSI 极简核心审查（零背景）

范围：`windows/YumeDiskSCSI/YumeDiskSCSI/**`，只按「极简核心」判据读代码，不看上层需求文档。

判据复述：只处理已经证实会发生、并且自己有权决定结果的事。上游会不会返回、回调会不会到达、对方会不会忘记通知，属于上游的契约；下游不靠猜上游违约来设计。例外只覆盖跨不可控边界的通信（StorPort、宿主媒体与走这条路的读写/接管 ack），不向内传染。

---

## 1. 结论摘要

| 类别 | 条数 |
|---|---|
| A 类｜下游猜上游 | 5 |
| B 类｜反向违反 | 4 |
| C 类｜无主等待 | 7 |
| D 类｜合法例外 | 7 |
| **合计** | **23** |

一句话结论：这个驱动里**大多数**等待确实落在宿主媒体 / StorPort 这条不可控边界上（D 类，合法），判据要求的"删掉猜上游的防御"在这里基本做到了。问题集中在三处：**驱动把自己的 DIRECT ACK 拷贝、自己的 worker 线程、自己的作业槽当成了不可信上游**。A 类全部出在这三处，B/C 类也大半与它们相关。

一个横向观察：三个常驻线程（flush / job / media）的停止都是"无超时 join"，而它们的执行体都可能进入驱动控制不了的调用（介质锁页、KMDF 完成回调）。判据允许下游等上游，但**不允许让卸载路径去 join 一个自己也在等别人的线程**——这就是 C 类的共同根。

---

## 2. A 类明细（下游猜上游）

### A1. DIRECT ACK 拷贝屏障的 5 秒 deadline

- **位置**：`queue/lifecycle/direct_copy/barrier.c` — `DiskWaitDirectAckCopiesIdle`（生产者为 `DiskQueueDirectAckBarrierSrb`；调用方为 `queue/lifecycle/flush/runner.c` 的 `DiskFlushThread` 和 `adapter/adapter.c` 的 `DiskResetBus`）
- **形态**：`YUME_DIRECT_ACK_COPY_TIMEOUT_MS = 5000` 的 deadline + 1 ms `KeDelayExecutionThread` 轮询 + 超时返回 FALSE，调用方据此把 reset 按失败完成。
- **假设的上游 / 是否被保证**：它等的是 `queue/write/ack/settle.c` 里 `DiskSettleWriteAckRange` 的 `RtlCopyMemory`。这段拷贝由提交 ack 的线程同步执行，是**本驱动自己的内核代码**，有界（≤ 1 MiB，页已锁）。没有任何代码或文档保证它"可能不返回"；5 秒这个数字完全是对自己代码的不信任。
- **违约后果**：一个本来会正常结束的拷贝被当成违约时，reset/abort SRB 被报成 `SRB_STATUS_ERROR`，`HwResetBus` 返回 FALSE——驱动对外宣布"复位没有完成"，而介质其实一致。轮询本身还会在最多 5 秒内每秒 1000 次唤醒。
- **正确归属**：拷贝的完成由驱动自己保证，屏障应该是一个无超时的等待（事件或计数归零后唤醒），不是"猜它可能不结束"。如果担心 reset 线程被调度挡住，那是调度问题，不是上游违约。这条边界的另一端（应用何时回 ack）已经在 `DiskAbortTargetPending` 之前用暂停+水位处理掉了，屏障这一段完全在可控域内。
- **严重度**：中 —— 会制造假的 reset 失败，而且它处理的违约在结构上不可能发生。

### A2. `SystemConfirmed`：靠"系统枚举过没有"猜 PnP 事件属于哪个实例

- **位置**：`core/defs.h`（字段）；写入 `scsi/scsi.c` 的 INQUIRY 分支、`adapter/adapter.c` 的 `DiskHandlePnpRequest`（StorStartDevice）；清 0 于 `queue/lifecycle/target/state.c` 的 `DiskResetQueueTargetStateLocked`；读取于 `core/job.c` 的 `DiskSettleSystemRemove`
- **形态**：`volatile LONG` 标志位 + 两套不一致的保护（复位时在 `EventSlot.Lock` 内写 0，INQUIRY/PnP 路径用 `InterlockedExchange` 不持锁）。
- **假设的上游 / 是否被保证**：PnP 移除通知"如果新实例还没被枚举，就一定属于旧实例"。驱动拿不到实例号，于是用这个布尔值推断事件归属。没有任何代码保证这条推断：INQUIRY 先读可见性、后写标志，中间可以插进一次 CreateDisk 的 `DiskBeginTargetInstance`（它把标志清 0）。旧实例的 INQUIRY 在复位之后落笔，就会把新实例标成"系统已确认"。
- **违约后果**：一条迟到的旧移除被当成新盘的移除，新盘的在途 I/O 被按 `STATUS_DEVICE_DOES_NOT_EXIST` 完成，并向应用补一条 `TargetRemoved`。盘还在，但应用被要求放手。
- **正确归属**：这是"事件身份"问题，不是超时问题，加一个去重布尔值不是解法。要么让移除路径带上实例号（由驱动在枚举/移除时维护映射），要么把这条推断明确写成与 PnP 的契约，并把读写统一到 `InstanceLock` 内。现状是"用无锁标志去猜一个无锁到达的事件属于谁"。
- **严重度**：中 —— 窗口窄，但后果是清掉一个健康盘的在途 I/O。

### A3. 读/写请求的 `Signature` + `Completed` 静默去重

- **位置**：`queue/read/read.c` — `DiskCompleteReadRequest`；`queue/write/write.c` — `DiskCompleteWriteRequest`；字段在 `queue/read/read.h`、`queue/write/write.h`
- **形态**：去重标志（`Signature` + `InterlockedExchange(Completed)`），命中即静默返回。
- **假设的上游 / 是否被保证**：某条结算路径可能重复到达。实际上所有调用点都先在队列锁内摘链（`DiskApplyReadAck` 摘链后找不到就返回 NOT_FOUND；`DiskCompleteTargetPendingInternal` 整表摘走；`DiskDetachPendingReadSiblingsLocked` 摘链），**摘链本身就是唯一的结算权**。重复结算只可能来自驱动自己的 bug，而注释里写的后果（Event 11 / `RaidUnitCompleteRequest` bugcheck）正是这种 bug 的表现。
- **违约后果**：第二次结算被丢掉，SRB 不会重复完成——正确；但它把一个所有权 bug 变成了一个没有日志的静默分支，且给读路径增加了两个字段的维护成本。写路径上 `DirectCopiesPending` 的 `!= 0` 夹紧（`settle.c`）是同一类"防自己"的补丁。
- **正确归属**：删掉这层去重，把"摘链者即结算者"写成不变量；真要防重复，用 DBG 断言把 bug 暴露出来，而不是在结算口再猜一次。写路径的"多持有者最后一个完成"是真实并发，保留；但"谁完成"的决定已经在锁内做完了，`Completed` 只是兜底。
- **严重度**：低 —— 行为上无害，但它把所有权错误藏起来了，和判据"下游可能出错、上游必须承受"里"必须承受"的那部分背道而驰。

### A4. 用 1 ms 轮询代替"排空/归零"的完成通知

- **位置**：`queue/lifecycle/flush/drain.c` — `DiskWaitFlushDrained`（`YUME_FLUSH_POLL_MS = 1`）；`queue/lifecycle/direct_copy/barrier.c` — `DiskWaitDirectAckCopiesIdle`
- **形态**：定时器（`KeDelayExecutionThread` 轮询）代替事件。
- **假设的上游 / 是否被保证**：队列排空、拷贝计数归零时"没有任何一方会通知"，所以只能定时去看。**推进条件确实由应用 ack 触发（那是 D 类边界）**，但从"ack 到达"到"队列变化"这一段完全在驱动内，结算点（`DiskSettleWriteAckRange`、`DiskCompleteWriteRequest`、`DiskMediaCompleteRequest`）是确定的、可以发信号的。轮询是在没有通知契约的情况下加的一层猜测。
- **违约后果**：每次 SYNCHRONIZE CACHE / 弹出 / reset 都按 1 ms 唤醒；最坏 30 秒（flush）、5 秒（屏障）持续轮询。没有正确性后果，只有延迟与 CPU。
- **正确归属**：把"排空"做成事件：结算点在计数跨过水位时 `KeSetEvent`，worker 无超时地等事件。对外仍是 D 类的 30 秒/5 秒预算，但预算由等待端计时，不再靠轮询去"看它有没有完成"。
- **严重度**：低 —— 不影响结果，但它是"不确定对方会通知"的典型形态。

### A5. `EjectPending` 的解除依赖上游后续动作

- **位置**：`core/defs.h`（字段）；置位 `scsi/scsi.c` 的 `SCSIOP_START_STOP_UNIT` 与 `queue/lifecycle/flush/runner.c` 的 `DiskQueueAdoptEjectSrb`；清除于 `DiskCompleteFlushRequest`（仅失败）、`core/protocol.c` 的 `DiskDeactivateTarget`、`state.c` 的复位
- **形态**：标志位 latch。
- **假设的上游 / 是否被保证**：成功弹出之后，"系统随后一定会移除 unit 或重置 target"。代码注释自己写了这句话。驱动内没有第二个出口。
- **违约后果**：上游不跟进时，这个盘永久拒绝一切写（`ABORTED COMMAND`），直到 remove 或 reset；应用侧看到"盘还在但不可写"，而且没有任何超时或事件告诉它为什么。
- **正确归属**：弹出成功只应表达"介质已交出"，拒写状态需要有驱动内的确定出口，或者绑定到一个明确的、有到达保证的 unit 移除事件上，而不是"等它发生"。如果上游确实保证会移除，就把这条写进契约；如果不保证，这个 latch 就是猜上游。
- **严重度**：低 —— 后果严重但触发依赖上游异常，且 reset/remove 能兜住。

---

## 3. B 类明细（把下游一定正确当前提）

### B1. `DiskJobSlotBusy` 看不见正在执行的作业

- **位置**：`core/job.c` — `DiskJobSlotBusy`、`DiskJobThread`；调用方 `adapter/adapter.c` — `DiskHandlePnpRequest`
- **形态**：扫描 `JobList` 的忙碌判断 + `SRB_STATUS_BUSY`。
- **假设**：作业只要还在队列里就"忙"，被 worker 取走执行之后就不需要再挡。但 `DiskJobThread` 在**执行前**就 `RemoveHeadList` + `JobCount--`，所以执行中的作业对 `DiskJobSlotBusy` 不可见。Create/Remove 靠 `State`（Creating/Removing）侥幸挡住；`YumeJobSystemRemove` 和 `YumeJobRemoveAll` 执行期间 `State` 仍是 Ready。
- **违约后果**：PnP 移除会在 worker 正执行 SystemRemove/RemoveAll 时就地调 `DiskSettleSystemRemove`。两条路径并发结算同一实例：队列摘链互斥，SRB 不会重复完成；但事件槽会多投一条 `TargetRemoved`（一边直接交付、一边 latch 给下一次 SubmitEventSlot），应用收到两条移除事件。
- **正确归属**：忙碌判断必须包含"正在执行的作业"（单独的 RunningTarget/RunningKind，或执行期间保留计数）。不能把"已出队"当成"已结束"。
- **严重度**：中 —— 并发窗口小，但"作业槽"存在的意义就是串行化这两条路径，这里漏了。

### B2. 写槽 payload 写失败后，请求没有任何一方完成

- **位置**：`queue/write/batch/fill.c` — `DiskDrainWriteSlots`（`DiskWriteWriteSlotPayload` 失败分支）
- **形态**：失败分支 + `RtlZeroMemory` 槽头，注释称"应用按头校验会跳过它"。
- **假设**：应用会跳过 `EventId == 0` 的槽，并且这个写请求还能被 ack 齐。前者是应用的事，后者不是：该请求的 `NextIssueSeq` 已经前进，`AckedCount` 永远到不了 `TotalSeq`，而驱动既没有写 `FinalStatus`，也没有把它摘出 `PendingWrites`。
- **违约后果**：该写 SRB 永远不完成（直到 reset/remove）；同盘的 SYNCHRONIZE CACHE 因为水位覆盖它，每次都要等满 30 秒再失败。一个本可当场报错的内部失败，变成了一个跨请求的挂起。
- **正确归属**：这是驱动自己的失败，就该由驱动给出确定结果：当场摘出 `PendingWrites`、写 `FinalStatus = STATUS_IO_DEVICE_ERROR`，按既有"最后一个持有者完成"规则完成 SRB。若这个分支真的不可达（选择函数保证了容量），就改成 DBG 断言，不要留一条静默制造挂起的路。
- **严重度**：中 —— 当前不可达，但它是"没给确定结果"的教科书形态。

### B3. flush 生产者与 flush worker 停止之间没有串行化

- **位置**：`queue/lifecycle/flush/runner.c` — `DiskQueueFlushSrb` / `DiskQueueAdoptEjectSrb`；`queue/lifecycle/direct_copy/barrier.c` — `DiskQueueDirectAckBarrierSrb`；停止方 `DiskShutdownFlushWorker`
- **形态**：无锁的 `FlushThreadHandle == NULL` 入口检查 + 无锁入队；停止顺序是"置 FlushStop → 唤醒并 join → 关句柄 → `DiskCancelFlushRequests`"。
- **假设**：检查通过之后 worker 不会停。生产者若在"检查"和"入队"之间被抢占，会把请求插进一个已经被扫过的链表。
- **违约后果**：该 SRB 永不完成（StorPort 挂住请求）；若是弹出请求，`EjectPending` 也永久置位，盘从此拒写。
- **正确归属**：入队与停止必须在同一把锁（`FlushLock`）内串行：入队时检查 `FlushStop`，停止时在锁内置位再唤醒；或者停止后重新扫一次链表。**前提**是 StorPort 在 `HwFreeAdapterResources` 之前不再投递 `HwStartIo`——如果这个前提成立（大概率成立），这层 `FlushThreadHandle` 检查本身就该删掉，而不是留一个"看起来在防、实际有洞"的竞态。
- **严重度**：低 —— 依赖 StorPort 的保证；但检查本身是坏的，要么删要么补严。

### B4. target 已失效的弹出请求直接报成功，但从未走过 StopPending

- **位置**：`queue/lifecycle/flush/runner.c` — `DiskFlushThread` 的"target 不可见 / 实例已变"分支
- **形态**：`DiskCompleteFlushRequest(extension, request, TRUE)`。
- **假设**：target 已被移除或复用时，弹出不需要真的走接管协议，报成功没有副作用。
- **违约后果**：应用收到 STOP UNIT 成功，却从没收到 `StopPending`，它手里的 staging 记录没有迁移。若 target 只是被复用而系统仍认为盘在，应用状态与驱动状态不一致；若盘确实没了，这个成功也没有表达"介质没交出去"。
- **正确归属**：如果盘确实不存在，按 `SRB_STATUS_NO_DEVICE` 或中止完成，让上层知道协议没有走完；不要用"成功"去表示"跳过了协议"。
- **严重度**：低。

---

## 4. C 类明细（无主等待）

### C1. 卸载 join 媒体 worker，而媒体 worker 可能在等介质

- **位置**：`media/worker.c` — `DiskShutdownMediaWorker`（`KeWaitForSingleObject(worker->ThreadObject)`）；等待点 `DiskPrepareMediaStaging` 的 `MmProbeAndLockPages`
- **形态**：无超时 join。
- **无主之处**：join 本身等的是驱动自己的线程，没问题；问题在**被等的线程自己也在等别人**——锁页会去取可分页视图的页，而视图可能是远端介质。介质无响应时，这个线程永远不会退出。
- **违约后果**：`HwFreeAdapterResources` 永久挂住（卸载不返回）。
- **正确归属**：内层等介质是 D 类合法的，不能加超时去猜它；出问题的是卸载路径指定了一个"自己也在等别人"的主体来推进。要么让卸载不依赖线程退出（不再建新线程 + 残留请求交给后续路径完成），要么明确接受"卸载可能被介质阻塞"并写进契约。
- **严重度**：中。

### C2. 卸载 / `ScsiUnitRemove` 等作业 worker，而作业执行体可能进入外部回调

- **位置**：`core/job.c` — `DiskShutdownJobWorker`；`adapter/adapter.c` — `DiskUnitControl`（`ScsiUnitRemove` 的 `KeWaitForSingleObject(&done)`）
- **形态**：无超时 join / 无超时事件等待。
- **无主之处**：`DiskExecuteRemoveAllJob → DiskFreeQueuedStateForInstances → DiskCompleteDetachedPostedBatches → DiskCompleteSlot` 会回调进 KMDF，这条链在驱动之外。`DiskShutdownJobWorker` 先 join 线程、后 `DiskCancelJobs`，所以一旦线程卡在外部回调里，这个等待没有出口。`ScsiUnitRemove` 的等待也顺着同一条链。
- **违约后果**：卸载挂住；`ScsiUnitRemove` 是同步回调，挂住会卡住 PnP 移除。
- **正确归属**：要么作业执行体保证不进入可能阻塞的调用（把完成动作延后到有界上下文），要么卸载不能无超时地 join 一个可能卡在外部回调里的线程。"提交方等自己的 worker"这个方向是对的，错在 worker 的推进权被交给了驱动外。
- **严重度**：中。

### C3. 卸载等 StorageRelease work item，work item 等 rundown，rundown 持有者在 media worker 手里

- **位置**：`core/protocol.c` — `DiskShutdownTargetStorage`（等 `StorageReleaseEvent`）、`DiskReleaseDetachedStorage`（`ExWaitForRundownProtectionRelease`）、`DiskDrainDetachedStorage`
- **形态**：事件握手 + rundown 排空。
- **无主之处**：`DiskShutdownTargetStorage` 等的确实是自己的 work item，但那个 work item 在等 rundown，而 rundown 的持有者是 `DiskMediaTryServe` 排队、由 media worker 结算的请求。链条最终落在 C1。
- **违约后果**：与 C1 相同，卸载挂住。
- **正确归属**：同 C1。另外这条链说明"卸载期间不得再接受 direct I/O"这条约束目前是靠 `StorageReleaseShutdown` 事后挡的，而不是靠入口。
- **严重度**：中。

### C4. 卸载 join flush worker，而 flush worker 的两段等待不看 `FlushStop`

- **位置**：`queue/lifecycle/flush/runner.c` — `DiskShutdownFlushWorker`；被等者 `queue/lifecycle/flush/stop.c` — `DiskWaitStopAck`（3 秒）、`queue/lifecycle/direct_copy/barrier.c` — `DiskWaitDirectAckCopiesIdle`（5 秒）
- **形态**：无超时 join；内层是有超时、但不观察停止标志的等待。
- **无主之处**：`DiskWaitFlushDrained` 每 1 ms 检查 `FlushStop`，所以 drain 段能及时退出；stop ack 和 copy barrier 不能。卸载的耗时因此取决于应用是否回 ack。
- **违约后果**：卸载最多被拖 3 秒或 5 秒；不是死锁，但"卸载等多久"由上游决定。
- **正确归属**：两段等待都应观察 `FlushStop`（醒来按失败完成）；或者明确写进契约"卸载最多等 8 秒"。
- **严重度**：低。

### C5. `StartEvent` 握手：CAS 与 ClearEvent 之间的空转

- **位置**：`media/worker.c` — `DiskStartMediaWorker`（CAS 之后才 `KeClearEvent`）、`DiskMediaWorkerStartRoutine`、`DiskShutdownMediaWorker`
- **形态**：状态机（NONE/CREATING/READY）+ 通知事件。
- **无主之处**：停止路径的 `while (state == CREATING) { KeWaitForSingleObject(&StartEvent); state = read(); }` 假设事件此刻一定是未置位的。若上一次建线程失败把 `StartEvent` 留在置位状态，这个循环会立即返回、再读 CREATING、再立即返回，在 work item 真正跑起来之前空转。推进权（work item）没有被挡住，但等待方不肯让出 CPU。
- **违约后果**：卸载路径空转至少一个调度量子；极端情况下（work item 排不上）表现为死等。
- **正确归属**：握手本身是对的（等的是自己的 work item）；但"置 CREATING"和"清事件"必须在同一临界区/同一顺序里完成（先 ClearEvent 再 CAS，或在锁内一起做），等待循环也只应等一次事件、醒来重读状态。
- **严重度**：低。

### C6. cancel slot 只收回批 owner，已经发出去的槽没有指定 ack 人

- **位置**：`queue/queue.c` — `DiskHandleCancelSlotIoctl`（读、写两支）
- **形态**：取消批并完成 owner；已发出的槽仍留在 `PendingReads` / `PendingWrites` 里等 ack。
- **无主之处**：取消完成之后，应用的请求已经拿回去了，它可能立刻复用甚至释放那块输出缓冲；但驱动这边仍有一批槽在等它回 ack（读路径还要从 `PayloadVa` / `KernelVa + offset` 拷数据）。驱动里没有任何字段记录"这些槽属于哪个批"，所以取消路径想收也收不回来。谁负责让这些 SRB 前进，代码里没有答案。
- **违约后果**：应用不再 ack 时，这些读/写 SRB 一直挂着，直到 target 被移除或 reset；读路径连超时都没有，完全静默；写路径会在下一次 flush 时表现为 30 秒超时。
- **正确归属**：二选一，并写进契约——(a) 取消只收回缓冲，已发出的槽仍由应用 ack，且缓冲在最后一个槽 ack 前不得复用；(b) 取消同时结算已发出的槽，那就需要在 `YUME_READ_REQUEST` / `YUME_WRITE_REQUEST` 上记录所属批（现在没有）。
- **严重度**：中。

### C7. 死客户端留下的 slot 状态：明确不排空，只等"下一次 teardown"

- **位置**：`control/control.c` — `DiskHandleAttachControl` 的注释与实现
- **形态**：不排空 + 依赖后续事件。
- **无主之处**：注释说残留状态"不再拥有活的请求"，所以 attach 时不收。但驱动里挂着的批和 pending 读写仍然占着队列与 SRB，它们的完成权被交给了一个没有确定时刻的"下一次会话关闭或卸载"。
- **违约后果**：客户端不带 close 标志消失时，这些 SRB 一直挂着；期间队列深度、flush 水位都被它们影响。
- **正确归属**：要么 attach 时排空（并说明为什么安全），要么由端点 detach / 会话切换显式收掉。不能把"谁来完成"留给一个不确定会不会发生的事件。
- **严重度**：低。

---

## 5. D 类明细（合法例外，简短）

边界统一是：**宿主媒体与走这条路的读写/接管 ack**，以及 **StorPort/端口驱动**。这些链的另一端我们改不了，等待、应答、超时、重试是协议本身。

| # | 位置 | 形态 | 为什么合法 |
|---|---|---|---|
| D1 | `flush/drain.c` `DiskWaitFlushDrained`，30 秒 | 轮询 + 超时 | 等的是应用对写槽的 ack；驱动无法替应用 ack。超时按失败完成是确定结果。轮询形态见 A4。 |
| D2 | `flush/runner.c` `YUME_STOP_DRAIN_TIMEOUT_MS`，5 秒 | 轮询 + 超时 | 同上，弹出第一段排空。与 D3 分开计预算是有意为之。 |
| D3 | `flush/stop.c` `DiskWaitStopAck`，3 秒 + attempt 编号 + latch/撤事件 | 事件 + 超时 + 序号 | 等的是应用的接管 ack。attempt 是协议的序号字段（防跨窗口迟到 ack），不是下游对上游的猜测；latch 是因为应用可能暂时没挂 event slot。 |
| D4 | `queue/write/ack/settle.c`、`queue/read/batch.c`、`queue/read/read.c` 的 ack 校验 | 位图去重、范围校验、`__try` 拷贝 | 应用传来的 ack 内容与地址属于跨边界协议；重复 ack 拒绝、失效地址转状态都是协议的一部分。 |
| D5 | `adapter/adapter.c` `DiskHandlePnpRequest` 的 `SRB_STATUS_BUSY` | 把等待交给 StorPort 重试 | 端口驱动是上游，为下游的重试兜底是判据明确允许的方向。 |
| D6 | `adapter/adapter.c` `DiskResetBus` 的 `KeGetCurrentIrql() >= DISPATCH_LEVEL` | 环境检查 | 回调 IRQL 由 StorPort 决定；返回 FALSE 是确定结果（复位未完成）。 |
| D7 | `flush/runner.c` `DiskCompleteFlushRequest` 失败时先清 `EjectPending` 再完成 SRB | 顺序保证 | 依赖 classpnp 重试 STOP；上游为下游兜底，允许。 |

---

## 6. 行动清单

### 删

1. `barrier.c` 的 5 秒 deadline 与"超时按失败完成"分支（A1）——改成无超时的完成等待。
2. `DiskWaitFlushDrained` / `DiskWaitDirectAckCopiesIdle` 的 1 ms 轮询（A4）——改成结算点发事件。
3. `DiskCompleteReadRequest` / `DiskCompleteWriteRequest` 的 `Signature` + `Completed` 静默去重（A3）——改成"摘链即结算"的不变量 + DBG 断言。
4. `settle.c` 里 `DirectCopiesPending != 0` 的夹紧（A3 附带）。
5. `fill.c` 里"写槽失败就清头跳过"的分支（B2）——改成当场按错误完成请求。
6. 若确认 StorPort 在 `HwFreeAdapterResources` 之前不再投递 I/O：删掉 flush 三个生产者的 `FlushThreadHandle == NULL` 检查（B3），否则按"改"补严。

### 改

1. `DiskJobSlotBusy` 纳入"正在执行"的作业（B1）。
2. flush 入队与停止在 `FlushLock` 内串行（B3）。
3. `DiskStartMediaWorker` 的"置 CREATING + 清事件"原子化（C5）。
4. `DiskWaitStopAck` / `DiskWaitDirectAckCopiesIdle` 观察 `FlushStop`（C4）。
5. 卸载路径的 join 与"等外部"解耦：media worker（C1）、job worker（C2）、StorageRelease 链（C3）。
6. `SystemConfirmed` 的读写统一到 `InstanceLock`（A2）。
7. 给 `EjectPending` 一个驱动内的确定出口（A5）。
8. cancel slot 同时结算已发出的槽，或在请求上记录所属批（C6）。
9. `DiskFlushThread` 的 stale-target 分支改按中止/无设备完成（B4）。
10. （判据外，安全）批结果缓冲（`KernelVa` / `ResultVa`）的写入没有 `__try`，而直连端点上它是提交进程的用户地址；与 payload 拷贝的保护方式对齐。

### 补契约

1. "每个投递出去的槽都必须被 ack"——读路径因此不需要超时（现状是对的），但要把这条写死，并处理 cancel 的例外。
2. cancel 的语义：只收回缓冲，还是连已发出的槽一起结算（C6）。
3. PnP 移除与实例归属：让移除带实例号，或明确 `SystemConfirmed` 的推断是协议的一部分（A2）。
4. 卸载期 StorPort 不再投递 I/O（B3 的前提）。
5. flush/eject 的 30 秒 / 5 秒 / 3 秒是与应用的协议预算，归属写在应用侧（D1–D3）。
6. 卸载可能被介质阻塞：接受就写进契约，不接受就改实现（C1–C3）。
