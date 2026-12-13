# 关闭承诺、安全不变式与审计基线

本文是 KMDF 会话关闭与 SCSI 单元 sweep 的契约单一来源。`concurrency.md` 只保留关闭
状态机摘要并链接到本文，不复制正文；README、testing 和审计索引只引用本文的编号。
关闭的模型（每个盘行自己的拆除事务、SCSI 单元自己的队列与 flush worker）见
[`docs/projects/driver/model.md`](../../projects/driver/model.md)。

## 1. 范围与责任边界

- **KMDF** 拥有 App 的数据面请求、`METHOD_OUT_DIRECT` 输出缓冲和 slot 对象。它决定
  请求何时可以完成，也就是缓冲何时可以还给 I/O manager。关闭时 KMDF 在每盘端点关闭后
  先撤销该盘仍活动的槽 owner，再移除子设备；整轮冷拔结束后再扫一遍活动表。应用先发
  `CANCEL_SLOT` 只是提前释放，不是关闭正确性的前提。
- **SCSI miniport** 拥有每块盘对应子适配器的单元、读/写 SRB、槽队列和页视图。它负责
  在关闭时停用单元、结算队列并完成 owner；`RemoveUnit` 在单元锁内置 `Removing` 与
  `AbortRequested` 之后 sweep 读/写队列，以 `CANCELLED` 完成系统 SRB。每个子适配器
  自己的事件通道在摘除 / 卸载时无条件以 `CANCELLED` 完成挂起提交。
- **App** 拥有业务缓存和 worker。App 的 worker 停机只有“全部退出”和“不返回”两种结果：
  没有 debug/release 预算差异，join 与宿主回调排空都无界；不存在保留盘对象让宿主导出的
  状态。App 侧单盘删除、会话级 `RemoveAllDisks` 和会话销毁由同一把会话生命周期门线性化：
  `AkClose` 持独占门 sweep，`AkRemoveDisk` 持共享门拆除；两者可以并发，close 会等已经
  进入的 remove 收尾。盘和会话都是不透明句柄：入口先 lookup+pin，失效后返回 `NOT_FOUND`，
  close 在释放 session 前等待所有 pin 与盘 entry 的会话引用归零。App 侧不参与内核的 claim、
  owner 计数或缓冲生命周期判断。
- **系统存储栈** 拥有物理/虚拟磁盘的 SRB 生命周期。物理拔出语义覆盖的是这一层，
  不覆盖 KMDF 与 SCSI 之间的 slot 控制请求。
- **关闭入口**：App 关闭会话句柄触发的 file cleanup、心跳超时后的 watchdog，以及带
  `YUMEDISK_SESSION_CLOSE_FLAG` 的 `REMOVE_ALL_DISKS`（应用主动 abort）。三者走同一条
  `ControlSessionClose` 流程，**不再区分来源**：关闭流程里没有 `Source` 字段，也没有按
  来源分叉的预算。关闭先把每个未决 `PrepareReady` 以 `CANCELLED` 完成（已经记录成功的
  决定保留），再等控制事务和子设备收尾；最后撤销仍活动的槽 owner，应用是否先取消批不
  影响这条路径。
- **安全弹出**是独立的系统路径：`START STOP UNIT(LoEj=1)` 只关新写门、排水、发
  `StopRequest`；应用成功 `StopResponse` 后才按冷拔语义取消两侧残留请求、交付
  `DeviceRemoved` 并拆子设备。失败/超时保留设备。会话关闭 / 强杀在等 ack 期间仍按冷拔
  立即取消，不受 ack 预算约束。

## 2. 承诺

1. 关闭开始后拒绝新的数据面提交；盘行先停用，再结算已有 owner。关闭没有全局生命周期
   队列，只逐盘拆除并等各自的 owner 结清。
2. 请求只在 miniport 不再写它的输出缓冲后完成；不存在“先完成请求、再赌 miniport
   不再写”的路径。
3. 每个交给 miniport 的 owner 要么被明确完成，要么仍被明确记录为 miniport 持有；
   不丢失所有权记录。KMDF 关闭在停单元、摘端点之后撤销仍活动的槽 owner，不需要应用
   先取消自己的批。
4. 每个 owner 只完成一次；完成权由单元锁内的完成标志（以及 KMDF 的 `CONTROL_SLOT.Settled`
   在 `Runtime->Lock` 内的认领）决定。
5. 关闭等待 owner 时不持有完成回调需要获取的锁，不形成等待环。
6. SCSI cleanup 是同步 sweep，不等待外部 I/O；它不返回就是驱动 bug。
7. **所有构建**都不因内部不变量失败而给出失败返回，也不静默泄漏；owner 未结清时
   关闭线程一直等到结清，失败表现为可见的硬挂。
8. 驱动不提供 debug-only 断言（历史设计里的 `KeBugCheckEx(0xE2, 'YDCS', ...)` sweep
   残留检查未实现）。正常路径与 release 完全一致；没有关闭阶段预算、没有超时后的
   abandon、没有故障注入；是否收干净以单元队列、页拷贝/排水/DIRECT 计数和运行时
   `PendingSlots` / `InFlightRequests` 两个计数为准。
9. 任何改变以上承诺、失败语义或不变式的提交，必须同时更新本文和审计索引。
10. 关闭 / 适配器卸载无条件以 `STATUS_CANCELLED` 完成挂起的事件提交、丢弃未交付记录，
    并清掉每盘的内部事件提交；不依赖 `WdfRequestMarkCancelable`。
11. 关闭无条件撤销所有仍活动的槽 owner：`READ_BATCH` / `WRITE_BATCH` / `CANCEL_SLOT`
    完成应用请求，`WATCH_UNIT_STOP` / `SUBMIT_EVENT_SLOT` 走各自的完成入口，均以
    `STATUS_CANCELLED` 结束。每盘在 `ControlMiniportClose` 之后、`ControlBusRemoveChild`
    之前先撤销该盘 generation 的已提交槽；整轮冷拔后再按会话扫一遍活动表。应用正常
    取消和驱动关闭撤销命中同一个槽时，只有一次请求完成和一次 `PendingSlots` 递减。
12. `RemoveUnit` 在端点已 attach 时直连控制端点，不走 `IOCTL_SCSI_MINIPORT` 队列。停
    单元命令因此不会排在它要清理的系统 SRB 后面；SCSI 在单元锁内置 `Removing` 和
    `AbortRequested` 后 sweep 读/写队列，以 `CANCELLED` 完成系统 SRB。端点不可用时才
    回退 StorPort。
13. 安全弹出在应用成功回 `StopResponse` 之前不取消任何一侧：单元只置 `EjectPending`、
    按水位排空在途写并交付 `StopRequest`；ack 成功后 SCSI 才 sweep 读/写队列和 posted
    批，KMDF 才在端点关闭后撤销该盘槽 owner，然后交付 `DeviceRemoved` 并移除子设备。
    排水超时、ack 超时或 ack 失败时设备保留、清 `EjectPending` 并重新接受新写，不进入
    取消和拆除。会话关闭 / 强杀是更高权威，不等 ack，直接按冷拔立即取消。
14. 单元拆除按数据面完成决策推进：`Reads` / `Writes` 在 job 进入 `DoneJobs`、确定不会
    再碰数据面时递减，`YdUnitWaitDataIdle` 只等 `Reads` / `Writes` / `PageWrites`。
    SRB 完成发生在计数归零之后，不参与拆除的空闲判定。

## 3. 安全不变式

每条都写成可检查的陈述。实现里的检查点和测试项见第 9 节。

| 编号 | 不变式 | 成立依据 |
| --- | --- | --- |
| `I1` | 输出缓冲只有在 miniport 不再写它之后才完成 | KMDF 只在 slot owner 完成时完成 WDFREQUEST；owner 完成由 miniport 的完成回调、cleanup sweep 或关闭撤销触发，撤销只在停单元、摘端点之后运行 |
| `I2` | cleanup 返回后，所有交出的 owner 已结清，或被明确记录为仍由 miniport 持有 | 每盘停单元、摘端点后，`ControlRuntimeRevokeDiskSlots` 以 `CANCELLED` 完成该盘活动槽；整轮结束后 `ControlRuntimeRevokeSlots` 扫活动表兜底；SCSI sweep 先完成时 KMDF 认领失败不再重复；事件通道的挂起提交以 `CANCELLED` 完成；KMDF 验证 `PendingSlots`、`InFlightRequests` 归零 |
| `I3` | 每个 owner 只完成一次 | 写路径在单元锁内的 `Completed`、`DrainFragments` 与 `DirectCopiesPending`；槽 owner 由 `CONTROL_SLOT.Settled` 在 `Runtime->Lock` 内认领，miniport 回调、内联结算和关闭撤销共用一个结算入口 |
| `I4` | 等待 owner 时不持有完成回调会获取的锁 | 关闭流程只在自己的事件上等待；`SessionLock`、单元锁和队列锁都不跨等待 |
| `I5` | sweep 只作用于已停用的单元实例 | 每个盘行先置 `Removing`，再由该盘自己的冷拔事务调用 RemoveUnit；RemoveUnit 在端点已 attach 时直连 `SubmitRoutine`，SCSI 在同一把单元锁内把单元切到 `Removing`、置 `AbortRequested`，之后才 sweep 读/写队列，最后由 `YdUnitStopMedia` 回到 `Terminated`。`ConfigureUnit` 只在单元 `Creating` 时受理 |
| `I6` | 关闭开始后不接收新 I/O | 关闭先翻会话 `Active -> Closing`；数据面准入是"读状态 + 加计数 + 再读状态"，关闭前没抢到的提交释放计数并失败；盘行随后进入 `Removing` |
| `I7` | SCSI cleanup 不等待宿主 I/O；单元清空后拆除完成 | 每盘冷拔在自己的调用线程上按固定顺序收尾：停单元（置 `Removing` 并在同一临界区 sweep 读/写队列）→ 停 page worker → 等 `Reads` / `Writes`（job 进入 `DoneJobs` 时已递减）与 `PageWrites` 归零 → 解映射视图；不等宿主 ack、不 join 别的模块线程。介质锁页卡死时拆除会停在该盘的页拷贝等待上——这是刻意依赖系统页调度，不是驱动不变量，见 `lifecycle-guarantees.md` §5 |
| `I8` | 所有构建都不静默泄漏、不自触发崩溃 | 等待全部是 `KeWaitForSingleObject(..., NULL)`；没有 abandon、没有阶段预算、没有测试钩子；owner 未结清时关闭线程永久阻塞 |
| `I9` | 收尾检查（未实现） | 历史设计里的 `#if DBG` sweep 残留断言当前未实现；不要按 `0xE2, 'YDCS'` 排查 |
| `I10` | 关闭 / 适配器卸载完成挂起的事件提交并清掉内部事件提交 | 会话关闭与卸载路径无条件以 `STATUS_CANCELLED` 完成每会话唯一的挂起应用提交、丢弃 SCSI 事件通道里未交付的记录、清掉每盘内部事件提交；不依赖 `WdfRequestMarkCancelable` |
| `I11` | 关闭不留下挂起的建盘握手 | 关闭在等控制事务前，对每个未释放盘行以 `CANCELLED` 完成挂起的 `PrepareReady` 并 signal `PrepareArriveEvent`（已经记录成功的决定保留）；随后等控制事务把已响应的建盘失败收尾。SCSI 侧常驻 Prepare worker 在适配器停止时由 `PrepareStop` 唤醒，不等待 KMDF |
| `I12` | 关闭完成不依赖应用先取消自己的批 | 关闭准入先翻 `Active -> Closing`，逐盘停提交并摘端点；`ControlRuntimeRevokeDiskSlots` 在端点关闭后、子设备移除前完成该盘 generation 的已提交槽，`ControlRuntimeRevokeSlots` 在冷拔结束后扫活动表兜底。应用正常 `CANCEL_SLOT`、SCSI sweep 与驱动撤销命中同一槽时由 `Settled` 只放行一个 |
| `I13` | 停单元命令不会被它要清理的系统 SRB 挡住 | `ControlDiskRemoveUnit` 在端点 attached 时通过 `ControlSlotSubmitControl` 直连 `SubmitRoutine`，不经 StorPort 队列；SCSI 的 `YdUnitRemove` 同步调用 `YdUnitTearDown`，在单元锁内置 `Removing`/`AbortRequested` 后 sweep 读/写队列并 `CANCELLED` 完成系统 SRB。端点不可用时才回退 StorPort IOCTL |
| `I14` | 安全弹出在 Ak 成功 ack 之前不取消、不拆除 | `YdUnitBeginEject` 只置 `EjectPending`、拒绝新写并把 flush 作业入队；`YdUnitEjectFinish(TRUE)` 只在 `StopResponse` 成功后才置 `Removing` 并调用 `YdUnitStopMedia` sweep 读/写队列和 posted 批。KMDF 的 `ControlDiskFinalizeEject` 只在 watch 成功后运行，在 `ControlMiniportClose` 之后、`DeviceRemoved`/子设备移除之前调用 `ControlRuntimeRevokeDiskSlots`。失败/超时保留设备、清 `EjectPending` 并重新开门；关闭/强杀走冷拔，不受 ack 约束 |
| `I15` | 单元拆除不会等已经不会再碰数据面的 SRB | `Reads` 在 job 进入 `DoneJobs`（`Outstanding == 0 && Copies == 0`）时、`Writes` 在 `YdWriteMaybeCompleteLocked`（`DrainFragments == 0 && DirectCopiesPending == 0`）内置位并递减；`YdReadCompleteJobs` / `YdWriteCompleteJob` 只完成 SRB，不再改计数。`YdUnitWaitDataIdle` 保留在 sweep 之后、SRB 完成之前 |

## 4. 失败语义

### 4.1 所有构建一致

- 关闭没有全局"生命周期队列"可等：它逐盘冷拔，每块盘走自己的直连 RemoveUnit / Detach /
  子设备移除；不重发清理命令。`STATUS_DEVICE_BUSY` 只是 `RemoveDisk` / 弹出对单盘或
  单单元状态的受理结果，不是关闭路径需要重试的中间态。
- 控制操作计数、提交/同步引用、子设备存活数、通知引用、运行时 `PendingSlots` /
  `InFlightRequests` 都无限等待，没有截止时间；`IoCallDriver` 的失败返回值原样上抛，
  不会被丢弃。
- 没有 abandon：不保留请求、不保留 runtime、不放弃端点，也没有“超时后泄漏一部分”的
  中间态。
- 清理真的卡死时，关闭线程永久阻塞；控制设备保持独占（打不开）、App 的 `CloseHandle`
  阻塞（退不掉）、系统关机等待该文件对象（重启卡住），只能断电。这是有意保留的 bug
  暴露方式，不是支持状态。

### 4.2 当前没有 debug-only 检查

历史设计里 SCSI sweep 末尾有一组 `#if DBG` 残留位（`0xE2, 'YDCS'`），当前未实现。
KMDF 与 SCSI 都没有 debug-only 分支，正常路径与 release 完全一致；是否收干净以各单元
队列为空、页拷贝/排水/DIRECT 计数归零、运行时 `PendingSlots` / `InFlightRequests`
归零为准。

## 5. 踩坑约束

改动关闭路径时必须守住以下规则；每条都来自已经发生过的缺陷或审计结论。

1. **不要用超时 + 宽松收尾掩盖 owner 未结清。** 曾经的 5 秒预算 + abandon 让
   `PendingSlotCount` 不归零的账本 bug 表现为“关闭成功、请求和缓冲泄漏”。
2. **重置队列前必须完成或明确转移 owner。** `YdReadSweepLocked` / `YdWriteSweepLocked`
   必须在退役 `PostedReadBatches` / `PostedWriteBatches` 的同时完成或转移其 owner，否则计数
   永远不归零。
3. **`InFlight != 0` 的写批只能摘链并置取消，不能提前完成。** 提交线程在
   单元锁外写 payload，提前完成会形成池 UAF 和二次完成。
4. **完成 WRITE SRB 前同时检查 `DirectCopiesPending` 和 `DrainFragments`。** 只检查
   其中一个会把仍在锁外拷贝的请求释放掉。
5. **按盘行实例拆除。** 每块盘的冷拔只作用于该盘行和它自己的子适配器；盘行在释放时清
   `generation`，子设备描述带 `DiskHandle + generation`，迟到的完成不能命中复用了同一
   句柄的新盘行。
6. **等待一律传 `NULL` 超时。** 没有“0 表示轮询一次”的约定，也没有无限等待哨兵值；
   需要截止时间的地方必须在注释里写明“谁让它前进、为什么等待方无法强制”。
7. **不保留“可用性优先”的泄漏开关。** 如果以后需要，必须单独立项并改写本节，不能
   在某一轮偷偷加第二条路径。
8. **不要在持有 `SessionLock`、单元锁或队列锁时等待 owner。** 等待只发生在
   自己的 zero 事件上，锁必须在等待前释放。
9. **App 侧 notify 不要重新取会话生命周期门。** `AkNotifyDiskDataChanged`
   可能在 worker 的宿主回调同步栈上调用；它只靠盘句柄 pin
   与盘 entry 的会话引用保活。若重新取共享门，会与 `AkClose` 的“持独占门等 worker
   join”形成死锁。
10. **槽 owner 只有一个完成入口。** `CONTROL_SLOT.Settled` 在 `Runtime->Lock` 内认领；
    SCSI 回调、内联结算和关闭撤销都走 `ControlSlotFinish`。不要在撤销之外增加第二套
    完成标志或第二份计数。
11. **先停提交和端点，再撤销槽。** 撤销依赖每盘 `ControlDiskWaitSubmits` 已经排空
    miniport 调用；在 `SubmitRefs` 未归零前撤销会完成仍被 miniport 写入的缓冲。每盘在
    `ControlMiniportClose` 之后撤销该盘 generation 的槽，再移除子设备；整轮结束后的
    会话级扫描只兜底没有命中逐盘代次的槽。
12. **停单元命令不排在它要清理的队列后面。** RemoveUnit 直连控制端点；StorPort
    队列可能仍被待处理的系统 SRB 占住，走 `IOCTL_SCSI_MINIPORT` 会让 `YdUnitTearDown`
    永远进不去。直连调用必须同步完成，返回 `STATUS_PENDING` 就是端点契约被破坏。
13. **安全弹出不要在 `StopResponse` 之前取消。** 弹出受理只关新写门、排水并投
    `StopRequest`；应用成功 ack 后才 sweep 和撤销槽。失败/超时保留设备，清
    `EjectPending` 并重新开门，由重试或冷拔处理。关闭 / 强杀不等 ack，直接按冷拔取消。
14. **数据面计数在完成决策点递减，不在 SRB 完成时递减。** sweep 先把 job 放进
    `DoneJobs` 并递减 `Reads` / `Writes`，`YdUnitWaitDataIdle` 才能观察到空闲；
    把递减留在 `YdReadCompleteJobs` / `YdWriteCompleteJob` 会让拆除在 sweep 之后永远
    等不到计数归零。

## 6. 不是缺陷的论证

后续审计可能重复提出以下质疑。逐条给出设计前提、为什么安全，以及“什么才算真缺陷”
的证据门槛。

### 6.1 “关闭没有超时，可能永久挂起”

单独不构成缺陷。关闭等待的是自己维护的 owner 计数，计数由 SCSI sweep 和 KMDF 撤销的
完成路径递减；SCSI cleanup 是同步、不等待外部 I/O 的 sweep（`I7`）。如果 cleanup
不返回或计数不归零，说明 `I2`/`I4`/`I7` 被破坏，是驱动 bug。要判缺陷，审计必须给出
具体路径：哪个 owner 不会被完成、哪把锁会形成环、或 cleanup 在哪个等待点阻塞。

### 6.2 “debug 和 release 行为一样，缺少早期发现手段”

有意为之。关闭的失败语义只有“等到结清”和“硬挂”两种，debug 提前返回会让 owner 仍在
使用已经可以被删除的对象（曾经的 5 秒返回就是一条释放后使用路径）。当前没有 debug-only
检查；正常路径与 release 完全一致。

### 6.3 “删除 abandon 后 App 无法恢复、必须断电”

有意为之。可恢复性让位于“不掩盖、不破坏内存”。只有正常关闭在没有破坏任何不变式的
情况下挂起，才算缺陷；如果是 `I2`/`I4`/`I7` 被破坏导致的挂起，这是设计选择的失败
表现，修的是底层 bug，不是把超时加回来。

### 6.4 “删除 abandon 后请求不再被完成”

失败路径就是无限等待。如果代码仍在 owner 未结清时完成请求，违反 `I1`，那才是缺陷。

### 6.5 “为什么没有关闭阶段预算了”

预算的作用是“超时后给出一个假结果”，而这个假结果会让调用方以为对象已经安全。现在
等待只有“结清”和“硬挂”，预算没有存在的理由；debug 也不再例外。

### 6.6 “sweep 可能漏掉某类批”

必须指出具体队列或 owner 没有被覆盖（例如某个新加的 posted 列表没有进入
`YdReadSweepLocked` / `YdWriteSweepLocked`）。指出即真缺陷，对应 `I2`。

### 6.7 “没有超时本身不安全”

安全性来自 `I1`（缓冲只在 miniport 不再写之后完成）和 `I2`（owner 结清），不来自
截止时间。超时无法让仍在使用的缓冲变安全；它只能把“不知道是否安全”变成“泄漏”或
“崩溃”。因此不能用“缺少超时”单独推出不安全。

## 7. 审计基线

- 后续审计先读本文和 `docs/validation/审计复核索引.md`。
- 关闭路径的问题必须引用上表中的不变式编号，并给出触发条件或代码路径。
- 只有“没有超时”“可能挂起”“无法恢复”“请求不完成”而没有不变式证据的，按
  `docs/development/audit-workflow.md` 第 6.1 节第 4 类“取舍成立但契约缺失”处理：
  契约已存在，不改代码，不重复上报。
- 如果审计认为某条不变式本身不成立，必须提出新的不变式和反例，进入设计决策，
  不当作普通缺陷修复。

## 8. 变更规则

- 任何改动如果改变承诺、不变式、失败语义、bugcheck code/参数或快照布局，必须在同一
  提交更新本文和审计索引。
- 不允许代码先改、契约后补，或 `concurrency.md`、README、testing 与本文出现两套
  说法。
- 新增检查或测试钩子，必须同时写明对应不变式编号和 release 行为。

## 9. 测试映射

| 不变式 | 验证方式 |
| --- | --- |
| `I1` | 正常读写 + close；direct write / drain 矩阵 |
| `I2` | cleanup 后 `PendingSlots` / `InFlightRequests` 验证；单元读/写队列与页写计数为空 |
| `I3` | reset/eject/close 交叉压测；二次完成和池计数检查 |
| `I4` | Driver Verifier Deadlock Detection；关闭时并发 I/O 压测 |
| `I5` | 并发 `CreateDisk` / `RemoveAllDisks` 压测；旧代次的完成不命中新盘行 |
| `I6` | 关闭期间发起新提交，确认返回失败而不是挂到新盘行 |
| `I7` | 结构检查 cleanup 只做停单元、sweep 读/写、等页拷贝/排水/DIRECT 归零、解映射；不等待宿主 ack，不 join 别的模块线程 |
| `I8` | 正常矩阵；一次可丢弃 VM 上的硬挂确认 |
| `I9` | 当前无实现；以单元队列、拷贝计数和运行时两个计数判断 sweep 是否收干净 |
| `I10` | 关闭 / 卸载时有挂起事件提交与未消费 `DeviceRemoved`，确认提交以 `CANCELLED` 完成且内部事件提交被清掉 |
| `I12` | 应用正常取消后立即关闭（取消先到）与强杀（撤销先到、SCSI completion 后到）各跑一轮；确认请求只完成一次、`PendingSlots` 归零、无残留盘 |
| `I13` | 有未完成系统 READ/WRITE 时强杀应用；确认 `RemoveUnit` 直连进入 `YdUnitTearDown`、系统 SRB 以 `CANCELLED` 完成、关闭不卡在 `IoCallDriver`。无 I/O 强杀、优雅关闭、页路径各跑一轮 |
| `I14` | 安全弹出：正常 ack 后确认两侧残留请求以 `CANCELLED` 完成并出现 `DeviceRemoved`；排水超时、ack 超时、ack 失败各一轮，确认设备保留、清 `EjectPending`、后续可重试；在等 ack 期间强杀应用，确认关闭仍立即冷拔 |
| `I15` | 有在途 READ/WRITE 时 `RemoveUnit` / 强杀：确认 sweep 后 `Reads`/`Writes` 归零、`YdUnitWaitDataIdle` 不阻塞，SRB 随后以 `CANCELLED` 完成 |

## 10. 依据

- 代码：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c`、
  `bus/disk.c`、`bus/bus.c`、`transport/runtime.c`、`transport/slot.c`、
  `transport/miniport.c`；
  `windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c`、
  `unit/unit.c`、`queue/lifecycle/flush.c`、`queue/read/batch.c`、
  `queue/write/batch.c`、`queue/event/event.c`、`adapter/adapter.c`。
- 引入提交：`83c9ab0a` 删除 abandon 并加入 debug fail-fast；2026-12-06 删除 debug
  预算、故障快照与故障注入，关闭语义在所有构建上统一。
- 历史：`docs/tmp/archive/2026-12-03-close-fail-fast/2026-12-03-abnormal-close-redesign.md`
  （问题、A-E 方案）、`docs/progress/2026-12-03/第四轮审计.md` 的 P1-3、
  `docs/tmp/archive/2026-12-03-close-fail-fast/todo-fail-fast后验证.md`。
