# 关闭承诺、安全不变式与审计基线

本文是 KMDF 会话关闭与 SCSI target sweep 的契约单一来源。`concurrency.md` 只保留关闭
状态机摘要并链接到本文，不复制正文；README、testing 和审计索引只引用本文的编号。
关闭的聚合模型（一个 `Drained` / 一个 `Terminated`）见
[`docs/projects/driver/model.md`](../../projects/driver/model.md)。

## 1. 范围与责任边界

- **KMDF** 拥有 App 的数据面请求、`METHOD_OUT_DIRECT` 输出缓冲和 slot 对象。它决定
  请求何时可以完成，也就是缓冲何时可以还给 I/O manager。
- **SCSI miniport** 拥有磁盘侧的读/写 SRB、target 队列和 media 视图。它负责
  在关闭时停用 target、结算队列并完成 owner；会话级事件通道的挂起提交在关闭 / 卸载时
  由驱动无条件以 `CANCELLED` 完成。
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
  watchdog。两者走同一条 `ControlSessionClose` 流程，**不再区分来源**：关闭流程里没有
  `Source` 字段，也没有按来源分叉的预算。

## 2. 承诺

1. 关闭开始后拒绝新的数据面提交；target 先停用，再结算已有 owner。
2. 请求只在 miniport 不再写它的输出缓冲后完成；不存在“先完成请求、再赌 miniport
   不再写”的路径。
3. 每个交给 miniport 的 owner 要么被明确完成，要么仍被明确记录为 miniport 持有；
   不丢失所有权记录。
4. 每个 owner 只完成一次；完成权由 `TargetLock` 内的完成标志（以及 KMDF 的 token
   匹配）决定。
5. 关闭等待 owner 时不持有完成回调需要获取的锁，不形成等待环。
6. SCSI cleanup 是同步 sweep，不等待外部 I/O；它不返回就是驱动 bug。
7. **所有构建**都不因内部不变量失败而给出失败返回，也不静默泄漏；owner 未结清时
   关闭线程一直等到结清，失败表现为可见的硬挂。
8. 驱动不提供 debug-only 断言（历史设计里的 `KeBugCheckEx(0xE2, 'YDCS', ...)` sweep
   残留检查未实现）。正常路径与 release 完全一致；没有关闭阶段预算、没有超时后的
   abandon、没有故障注入；是否收干净以各模块聚合位与计数为准。
9. 任何改变以上承诺、失败语义或不变式的提交，必须同时更新本文和审计索引。
10. 关闭 / 适配器卸载无条件以 `STATUS_CANCELLED` 完成挂起的事件提交、丢弃未交付记录，
    并清空 `TargetRemovedPending`；不依赖 `WdfRequestMarkCancelable`。

## 3. 安全不变式

每条都写成可检查的陈述。实现里的检查点和测试项见第 9 节。

| 编号 | 不变式 | 成立依据 |
| --- | --- | --- |
| `I1` | 输出缓冲只有在 miniport 不再写它之后才完成 | KMDF 只在 slot owner 完成时完成 WDFREQUEST；owner 完成由 miniport 的完成回调或 cleanup sweep 触发 |
| `I2` | cleanup 返回后，所有交出的 owner 已结清，或被明确记录为仍由 miniport 持有 | SCSI sweep 完成 pending SRB 和 posted 批；事件通道的挂起提交以 `CANCELLED` 完成；KMDF 验证 `PendingSlots`、`InFlightRequests`、`ActiveSlots` 归零 |
| `I3` | 每个 owner 只完成一次 | KMDF 按 `CTRL_SLOT.Token` 只回调一次，以及写路径在 `TargetLock` 内的 `Completed`、`DrainFragments` 与 `DirectCopiesPending` |
| `I4` | 等待 owner 时不持有完成回调会获取的锁 | 关闭流程只在自己的事件上等待；`SessionLock`、`TargetLock` 和队列锁都不跨等待 |
| `I5` | sweep 只作用于已停用的目标实例 | `RemoveAllDisks` 是控制器作业队列里的作业；`YdStateBeginRemove` 在同一把 `TargetLock` 内把 target 从 `Ready` 切到 `Removing`，数据 / 媒体两块模块清空后才由 `YdStateFinishRemove` 回到 `Empty`，`CreateDisk` 只在 `Empty` 受理 |
| `I6` | 关闭开始后不接收新 I/O | 关闭路径在同一个 `HwStartIo` 里排清扫作业并置 `EndpointClosing`、清端点；此后新提交返回失败 |
| `I7` | SCSI cleanup 不等待宿主 I/O；模块终止收位后拆除完成 | 控制器只发关闭命令、收数据 / 媒体 `Terminated` 聚合位（事件通道不参与拆除），不等宿主 ack、不 join 模块线程；媒体 worker 退出与视图解映射归模块自己。介质锁页卡死时拆除会停在该 target 的收位上——这是刻意依赖系统页调度，不是驱动不变量，见 `lifecycle-guarantees.md` §5 |
| `I8` | 所有构建都不静默泄漏、不自触发崩溃 | 等待全部是 `KeWaitForSingleObject(..., NULL)`；没有 abandon、没有阶段预算、没有测试钩子；owner 未结清时关闭线程永久阻塞 |
| `I9` | 收尾检查（未实现） | 历史设计里的 `#if DBG` sweep 残留断言当前未实现；不要按 `0xE2, 'YDCS'` 排查 |
| `I10` | 关闭 / 适配器卸载完成挂起的事件提交并清空 `TargetRemovedPending` | 会话关闭与卸载路径无条件以 `STATUS_CANCELLED` 完成每会话唯一的挂起提交、丢弃未交付记录、清空该位；不依赖 `WdfRequestMarkCancelable` |

## 4. 失败语义

### 4.1 所有构建一致

- 清理命令只发一次，结果原样返回；对 `STATUS_DEVICE_BUSY` 不再重发（SCSI 的清扫已经是
  控制器作业队列里的作业，不再返回 BUSY）。
- 计数排空、runtime stop、miniport detach 都无限等待，没有截止时间；`IoCallDriver` 的
  失败返回值原样上抛，不会被丢弃。
- 没有 abandon：不保留请求、不保留 runtime、不放弃 miniport 句柄，也没有“超时后泄漏
  一部分”的中间态。
- 清理真的卡死时，关闭线程永久阻塞；控制设备保持独占（打不开）、App 的 `CloseHandle`
  阻塞（退不掉）、系统关机等待该文件对象（重启卡住），只能断电。这是有意保留的 bug
  暴露方式，不是支持状态。

### 4.2 唯一的 debug-only 检查

SCSI sweep 末尾的残留断言。它不改变任何等待语义，只在 sweep 结束后核对“应该被清空的
队列是否真的空了”。

| 位 | 含义 |
| --- | --- |
| `0x01` | `PostedReadBatches` 非空 |
| `0x02` | `PendingReads` 非空 |
| `0x04` | `PendingReadCount != 0` |
| `0x10` | `PostedWriteBatches` 非空 |
| `0x20` | `PendingWrites` 非空 |
| `0x40` | `PendingWriteCount != 0` |

KMDF 侧不再有任何 `#if DBG` 分支。

## 5. 踩坑约束

改动关闭路径时必须守住以下规则；每条都来自已经发生过的缺陷或审计结论。

1. **不要用超时 + 宽松收尾掩盖 owner 未结清。** 曾经的 5 秒预算 + abandon 让
   `PendingSlotCount` 不归零的账本 bug 表现为“关闭成功、请求和缓冲泄漏”。
2. **重置队列前必须完成或明确转移 owner。** `YdDataSweepTarget` 必须在退役
   `PostedReadBatches` / `PostedWriteBatches` 的同时完成或转移其 owner，否则计数
   永远不归零。
3. **`InFlight != 0` 的写批只能摘链并置取消，不能提前完成。** 排水线程在
   `TargetLock` 外写 payload，提前完成会形成池 UAF 和二次完成。
4. **完成 WRITE SRB 前同时检查 `DirectCopiesPending` 和 `DrainFragments`。** 只检查
   其中一个会把仍在锁外拷贝的请求释放掉。
5. **`RemoveAllDisks` 必须按实例快照 sweep。** 缺少实例检查时，旧 sweep 会把并发
   `CreateDisk` 复用后的新队列重置掉。
6. **等待一律传 `NULL` 超时。** 没有“0 表示轮询一次”的约定，也没有无限等待哨兵值；
   需要截止时间的地方必须在注释里写明“谁让它前进、为什么等待方无法强制”。
7. **不保留“可用性优先”的泄漏开关。** 如果以后需要，必须单独立项并改写本节，不能
   在某一轮偷偷加第二条路径。
8. **不要在持有 `SessionLock`、`TargetLock` 或队列锁时等待 owner。** 等待只发生在
   自己的 zero 事件上，锁必须在等待前释放。
9. **App 侧 notify/report 不要重新取会话生命周期门。** `AkNotifyDiskDataChanged` /
   `AkReportStagingAdopted` 可能在 worker 的宿主回调同步栈上调用；它们只靠盘句柄 pin
   与盘 entry 的会话引用保活。若重新取共享门，会与 `AkClose` 的“持独占门等 worker
   join”形成死锁。

## 6. 不是缺陷的论证

后续审计可能重复提出以下质疑。逐条给出设计前提、为什么安全，以及“什么才算真缺陷”
的证据门槛。

### 6.1 “关闭没有超时，可能永久挂起”

单独不构成缺陷。关闭等待的是自己维护的 owner 计数，计数由 sweep 内的完成回调递减；
SCSI cleanup 是同步、不等待外部 I/O 的 sweep（`I7`）。如果 cleanup 不返回或计数不归零，
说明 `I2`/`I4`/`I7` 被破坏，是驱动 bug。要判缺陷，审计必须给出具体路径：哪个 owner
不会被完成、哪把锁会形成环、或 cleanup 在哪个等待点阻塞。

### 6.2 “debug 和 release 行为一样，缺少早期发现手段”

有意为之。关闭的失败语义只有“等到结清”和“硬挂”两种，debug 提前返回会让 owner 仍在
使用已经可以被删除的对象（曾经的 5 秒返回就是一条释放后使用路径）。唯一的 debug-only
检查是 §4.2 的 sweep 残留断言——它不改变等待行为，只核对结果。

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
`YdDataSweepTarget`）。指出即真缺陷，对应 `I2`。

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
| `I2` | cleanup 后 `PendingSlots` / `InFlightRequests` / `ActiveSlots` 验证；SCSI sweep 残留断言 |
| `I3` | reset/eject/close 交叉压测；二次完成和池计数检查 |
| `I4` | Driver Verifier Deadlock Detection；关闭时并发 I/O 压测 |
| `I5` | 并发 `CreateDisk` / `RemoveAllDisks` 压测；旧 sweep 不重置新实例 |
| `I6` | 关闭期间发起新提交，确认返回失败而不是挂到新 target |
| `I7` | 结构检查 cleanup 只做停用/完成/摘链/重置 |
| `I8` | 正常矩阵；一次可丢弃 VM 上的硬挂确认 |
| `I9` | 当前无实现；以聚合位与计数判断 sweep 是否收干净 |
| `I10` | 关闭 / 卸载时有挂起事件提交与未消费 `TargetRemoved`，确认提交以 `CANCELLED` 完成且该位清零 |

## 10. 依据

- 代码：`windows/YumeDiskKMDF/YumeDiskKMDF/session/session.c`、
  `transport/runtime.c`、`transport/miniport/miniport.c`、`transport/slot/slot.c`；
  `windows/YumeDiskSCSI/YumeDiskSCSI/control/control.c`、`core/controller.c`、
  `core/state.c`、`queue/lifecycle/pending.c`、`queue/lifecycle/flush.c`、
  `media/media.c`、`adapter/adapter.c`。
- 引入提交：`83c9ab0a` 删除 abandon 并加入 debug fail-fast；2026-12-06 删除 debug
  预算、故障快照与故障注入，关闭语义在所有构建上统一。
- 历史：`docs/tmp/archive/2026-12-03-close-fail-fast/2026-12-03-abnormal-close-redesign.md`
  （问题、A-E 方案）、`docs/progress/2026-12-03/第四轮审计.md` 的 P1-3、
  `docs/tmp/archive/2026-12-03-close-fail-fast/todo-fail-fast后验证.md`。
