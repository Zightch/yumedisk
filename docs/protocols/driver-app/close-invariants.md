# 关闭承诺、安全不变式与审计基线

本文是 KMDF 会话关闭与 SCSI target sweep 的契约单一来源。`concurrency.md` 只保留关闭
状态机摘要并链接到本文，不复制正文；README、testing 和审计索引只引用本文的编号。

## 1. 范围与责任边界

- **KMDF** 拥有 App 的数据面请求、`METHOD_OUT_DIRECT` 输出缓冲和 slot 对象。它决定
  请求何时可以完成，也就是缓冲何时可以还给 I/O manager。
- **SCSI miniport** 拥有磁盘侧的读/写 SRB、target 队列、事件槽和 media 视图。它负责
  在关闭时停用 target、结算队列并完成 owner。
- **App** 拥有业务缓存和 worker。App 的 worker 停机只有“全部退出”和“不返回”两种结果：
  debug 构建第一次 join 超时只关闸并等回调归零，第二次仍超时才留下快照并触发调试断点，
  release 构建无限等待；不存在保留盘对象让宿主导出的状态。App 侧单盘删除、会话级
  `RemoveAllDisks` 和会话销毁由同一把会话生命周期门线性化：`AkClose` 持独占门 sweep，
  `AkRemoveDisk` 持共享门拆除；两者可以并发，close 会等已经进入的 remove 收尾。
  盘和会话都是不透明句柄：入口先 lookup+pin，失效后返回 `NOT_FOUND`，close 在释放
  session 前等待所有 pin 与盘 entry 的会话引用归零。App 侧不参与内核的 claim、owner
  计数或缓冲生命周期判断。
- **系统存储栈** 拥有物理/虚拟磁盘的 SRB 生命周期。物理拔出语义覆盖的是这一层，
  不覆盖 KMDF 与 SCSI 之间的 slot 控制请求。
- **关闭入口** 只有两条：App 关闭会话句柄触发的 file cleanup，以及心跳超时后的
  watchdog。两者走同一条关闭流程，只是 `Source` 不同。

## 2. 承诺

1. 关闭开始后拒绝新的数据面提交；target 先停用，再结算已有 owner。
2. 请求只在 miniport 不再写它的输出缓冲后完成；不存在“先完成请求、再赌 miniport
   不再写”的路径。
3. 每个交给 miniport 的 owner 要么被明确完成，要么仍被明确记录为 miniport 持有；
   不丢失所有权记录。
4. 每个 owner 只完成一次；完成权由单一的 CAS / 引用计数决定。
5. 关闭等待 owner 时不持有完成回调需要获取的锁，不形成等待环。
6. SCSI cleanup 是同步 sweep，不等待外部 I/O；它不返回就是驱动 bug。
7. 生产（release）构建不因内部不变量失败而自触发崩溃，也不静默泄漏；失败表现为
   可见的硬挂。
8. 调试（debug/checked）构建在安全不变式被破坏或关闭阶段超时时留下快照并 bugcheck。
9. 任何改变以上承诺、失败语义或不变式的提交，必须同时更新本文和审计索引。

## 3. 安全不变式

每条都写成可检查的陈述。实现里的检查点和测试项见第 9 节。

| 编号 | 不变式 | 成立依据 |
| --- | --- | --- |
| `I1` | 输出缓冲只有在 miniport 不再写它之后才完成 | KMDF 只在 slot owner 完成时完成 WDFREQUEST；owner 完成由 miniport 的完成回调或 cleanup sweep 触发 |
| `I2` | cleanup 返回后，所有交出的 owner 已结清，或被明确记录为仍由 miniport 持有 | SCSI sweep 完成 pending SRB、事件槽和 posted 批；KMDF 验证 `PendingSlotCount`、`InFlightRequestCount` 归零 |
| `I3` | 每个 owner 只完成一次 | `CTRL_ASYNC_SLOT_REQUEST.CompletionState` 的唯一 CAS，以及写路径的 `Completed` 和引用计数 |
| `I4` | 等待 owner 时不持有完成回调会获取的锁 | 关闭流程只在自己的事件上等待；`SessionLock`、`InstanceLock` 和队列锁都不跨等待 |
| `I5` | sweep 只作用于已停用的目标实例 | `RemoveAllDisks` 先 all-or-nothing 取全部 per-target 生命周期栅栏，再快照 `Instance`；结算和 sweep 都按快照复查，并发 `CreateDisk` 复用后旧 sweep 跳过 |
| `I6` | 关闭开始后不接收新 I/O | `RemoveAllDisks` 取到全部栅栏后先置 `ControlEndpointClosing`，再停用 target；此后新提交返回失败。栅栏获取前已经提交的请求由本次 sweep 结算 |
| `I7` | SCSI cleanup 不等待外部 I/O，不返回就是驱动 bug | `DiskHandleRemoveAllDisks` 只做停用、完成、摘链和重置；media unmap 交给 PASSIVE work item，不在 sweep 内等待 |
| `I8` | release 不静默泄漏、不自触发崩溃 | release 使用 `CTRL_WAIT_INFINITE_MS`；没有 abandon、没有 debug 检查、没有测试钩子；清理卡死时关闭线程永久阻塞 |
| `I9` | debug 构建在 `I1`-`I7` 被破坏时留下快照并 bugcheck | `ControlCloseFaultRecord` 填 `CTRL_CLOSE_FAULT` 后 `KeBugCheckEx(0xE2, 'YDCF', reason, stage, &fault)`；SCSI sweep 残留用 `0xE2, 'YDCS'` |

## 4. 失败语义与构建分流

### 4.1 debug / checked 构建

| 阶段 | 检测窗口 | 违约处理 |
| --- | --- | --- |
| 发 cleanup | 5 秒 | `reason=Timeout, stage=CleanupSend` bugcheck |
| in-flight 排空 | 1 秒 | `reason=Residual, stage=InFlightDrain` bugcheck |
| slot 排空 | 1 秒 | `reason=Residual, stage=SlotDrain` bugcheck |
| runtime stop | 1 秒 | `reason=Timeout, stage=RuntimeStop` bugcheck |
| miniport detach | 1 秒 | `reason=Timeout, stage=DetachHandle` bugcheck |
| SCSI sweep 残留 | sweep 末尾 | `0xE2, 'YDCS', target, residualMask` bugcheck |

`CTRL_CLOSE_FAULT` 固定字段：

| 字段 | 含义 |
| --- | --- |
| `Signature` / `Version` | `'YDCF'` / 1 |
| `Reason` | `Timeout` / `Residual` / `UnsafeFailure` |
| `Stage` | `CleanupSend` / `InFlightDrain` / `SlotDrain` / `RuntimeStop` / `DetachHandle` / `OwnerWait` |
| `Source` | `EvtFileCleanup` 或 watchdog |
| `TargetId` | 关闭覆盖全部 target 时为 `0xFFFFFFFF` |
| `SessionId` | 失败会话 |
| `PendingSlotCount` / `InFlightRequestCount` / `ActiveCount` | 失败时的计数快照 |
| `LastStatus` | 最后一个阶段返回的 NTSTATUS |
| `Tick` | 故障时间，`KeQuerySystemTimePrecise` |

SCSI 残留 mask：

| 位 | 含义 |
| --- | --- |
| `0x01` | `PostedReadBatches` 非空 |
| `0x02` | `PendingReads` 非空 |
| `0x04` | `PendingReadCount != 0` |
| `0x10` | `PostedWriteBatches` 非空 |
| `0x20` | `PendingWrites` 非空 |
| `0x40` | `PendingWriteCount != 0` |

### 4.2 release 构建

- 不编译 `CTRL_CLOSE_FAULT` 快照、bugcheck 和测试钩子。
- 清理发送、计数排空、runtime stop、miniport detach 都使用
  `CTRL_WAIT_INFINITE_MS`，没有截止时间。
- 没有 abandon：不保留请求、不保留 runtime、不放弃 miniport 句柄。
- 清理真的卡死时，关闭线程永久阻塞；控制设备保持独占（打不开）、App 的
  `CloseHandle` 阻塞（退不掉）、系统关机等待该文件对象（重启卡住），只能断电。
  这是有意保留的 bug 暴露方式，不是支持状态。

### 4.3 测试钩子（仅 debug）

| 注册表值（`HKLM\SYSTEM\CurrentControlSet\Services\YumeDiskKMDF\Parameters`） | 作用 |
| --- | --- |
| `TestCloseTimeoutMs`（DWORD，0–60000） | 覆盖 cleanup 阶段的检测窗口；0 表示只轮询一次。正常 cleanup 是同步 sweep，可能在内联完成，不保证超时；用于验证 cleanup 真的处于 pending 时的超时路径 |
| `TestDropSlotRelease`（DWORD，非 0） | 在文件对象创建时置位，关闭期间丢弃 owner release，用于验证 `I2` 残差检查（已实测命中 `Residual/InFlightDrain`） |

release 构建不编译读取逻辑，带这些值也不会改变行为。

## 5. 踩坑约束

改动关闭路径时必须守住以下规则；每条都来自已经发生过的缺陷或审计结论。

1. **不要用超时 + 宽松收尾掩盖 owner 未结清。** 5 秒预算 + abandon 曾让
   `PendingSlotCount` 不归零的账本 bug 表现为“关闭成功、请求和缓冲泄漏”。
2. **重置队列前必须完成或明确转移 owner。** `DiskFreeQueuedState` 只重置
   `PostedReadBatches` / `PostedWriteBatches` 而不完成 owner，会让计数永远不归零。
3. **`InFlight != 0` 的写批只能摘链并置取消，不能提前完成。** 排水线程在
   `WriteQueueLock` 外写 payload，提前完成会形成池 UAF 和二次完成。
4. **完成 WRITE SRB 前同时检查 `DirectCopiesPending` 和 `DrainFragments`。** 只检查
   其中一个会把仍在锁外拷贝的请求释放掉。
5. **`RemoveAllDisks` 必须按实例快照 sweep。** 缺少实例检查时，旧 sweep 会把并发
   `CreateDisk` 复用后的新队列重置掉。
6. **`TimeoutMs == 0` 是立即轮询，不是无限等待。** release 的无限等待必须使用
   `CTRL_WAIT_INFINITE_MS`（等待时传 `NULL`），否则会变成忙轮询或提前超时。
7. **release 不保留“可用性优先”的泄漏开关。** 如果以后需要，必须单独立项并改写
   本节，不能在本轮偷偷加第二条路径。
8. **不要在持有 `SessionLock`、`InstanceLock` 或队列锁时等待 owner。** 等待只发生在
   自己的 zero 事件上，锁必须在等待前释放。
9. **App 侧 notify/report 不要重新取会话生命周期门。** `AkNotifyDiskDataChanged` /
   `AkReportStagingAdopted` 可能在 worker 的宿主回调同步栈上调用；它们只靠盘句柄 pin
   与盘 entry 的会话引用保活。若重新取共享门，会与 `AkClose` 的“持独占门等 worker
   join”形成死锁。

## 6. 不是缺陷的论证

后续审计可能重复提出以下质疑。逐条给出设计前提、为什么安全，以及“什么才算真缺陷”
的证据门槛。

### 6.1 “release 没有超时，可能永久挂起”

单独不构成缺陷。关闭等待的是自己维护的 owner 计数，计数由 sweep 内的完成回调递减；
SCSI cleanup 是同步、不等待外部 I/O 的 sweep（`I7`）。如果 cleanup 不返回或计数不归零，
说明 `I2`/`I4`/`I7` 被破坏，是驱动 bug。要判缺陷，审计必须给出具体路径：哪个 owner
不会被完成、哪把锁会形成环、或 cleanup 在哪个等待点阻塞。

### 6.2 “debug bugcheck 不在 release 开启”

有意为之。release 不因内部断言崩溃；debug/checked 是发现和定位 bug 的工具。只有两种
情况算缺陷：debug 在健康关闭上误报（正常路径零误报），或 release 静默泄漏/踩内存
（例如仍然存在提前完成请求的路径）。

### 6.3 “删除 abandon 后 App 无法恢复、必须断电”

有意为之。可恢复性让位于“不掩盖、不破坏内存”。只有正常关闭在没有破坏任何不变式的
情况下挂起，才算缺陷；如果是 `I2`/`I4`/`I7` 被破坏导致的挂起，这是设计选择的失败
表现，修的是底层 bug，不是把超时加回来。

### 6.4 “删除 abandon 后请求不再被完成”

失败路径已改为：debug 填快照并 bugcheck，release 永久等待。如果代码仍在 owner 未结清
时完成请求，违反 `I1`，那才是缺陷。

### 6.5 “5 秒预算还在”

`CTRL_SESSION_CLOSE_BUDGET_MS` 只在 debug 构建作为 cleanup 阶段的检测窗口。release
使用无限等待；如果 release 用它做超时兜底，才是缺陷。

### 6.6 “sweep 可能漏掉某类批”

必须指出具体队列或 owner 没有被覆盖（例如某个新加的 posted 列表没有进入
`DiskDetachPostedBatchesLocked`）。指出即真缺陷，对应 `I2`。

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
- 新增关闭路径的检查或测试钩子，必须同时写明对应不变式编号和 release 行为。

## 9. 测试映射

| 不变式 | 验证方式 |
| --- | --- |
| `I1` | 正常读写 + close；direct write / drain 矩阵；debug 的 `TestDropSlotRelease` 残差检查 |
| `I2` | cleanup 后 `PendingSlotCount` / `InFlightRequestCount` 验证；SCSI sweep 残留检查 |
| `I3` | reset/eject/close 交叉压测；二次完成和池计数检查 |
| `I4` | Driver Verifier Deadlock Detection；关闭时并发 I/O 压测 |
| `I5` | 并发 `CreateDisk` / `RemoveAllDisks` 压测；旧 sweep 不重置新实例 |
| `I6` | 关闭期间发起新提交，确认返回失败而不是挂到新 target |
| `I7` | 结构检查 cleanup 只做停用/完成/摘链/重置；`TestCloseTimeoutMs=0` 在 cleanup 处于 pending 时命中超时，同步 cleanup 不保证触发 |
| `I8` | release 正常矩阵；一次可丢弃 VM 上的硬挂确认 |
| `I9` | 注入 dump 的 `!analyze -v` + `CTRL_CLOSE_FAULT` 字段解析 |

## 10. 依据

- 代码：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c`、
  `session/close/fault.c`、`session/close/inject.c`、`transport/runtime.c`、
  `transport/miniport/miniport.c`、`transport/slot/slot.c`；
  `windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c`、
  `queue/lifecycle/target/state.c`、`queue/lifecycle/target/pending.c`。
- 引入提交：`83c9ab0a` 删除 abandon 并加入 debug fail-fast；本轮后续提交补测试钩子和
  文档。
- 历史：`docs/tmp/archive/2026-12-03-close-fail-fast/2026-12-03-abnormal-close-redesign.md`
  （问题、A-E 方案）、`docs/progress/2026-12-03/第四轮审计.md` 的 P1-3、
  `docs/tmp/archive/2026-12-03-close-fail-fast/todo-fail-fast后验证.md`。
