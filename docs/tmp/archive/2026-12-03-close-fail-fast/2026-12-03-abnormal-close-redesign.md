# 异常关闭路径与数据面缓冲所有权（草案）

日期：2026-12-03
状态：方案 C 待决策，未排期。本轮已修掉触发 abandon 的实现缺陷和两个写路径窗口，本文件余下的部分是"要不要重做异常关闭路径"的选择。本文件只记录问题、历史和候选方案，不代表已确定的做法。

## 问题

KMDF 关闭会话时，数据面请求的输出缓冲同时承担两个角色：

- 作为 App 的 IOCTL 输出缓冲，生命周期跟 IRP 走，`WdfRequestCompleteWithInformation` 一返回就被 I/O manager 回收。
- 作为 miniport 写 slot 结果的区域，生命周期跟 miniport 那次提交走，可能更晚结束。

两个生命周期不一致。关闭预算（`CTRL_SESSION_CLOSE_BUDGET_MS = 5000`，`session/session.c:12`）用完时，`ControlTransportRuntimeAbandon` 只能在"提前回收"和"永远不回收"之间二选一。

## 触发条件

1. cleanup 消息超时，miniport 在预算内没有响应。
2. cleanup 成功，但 `PendingSlotCount` 不归零。`DiskFreeQueuedState`（`queue/lifecycle/target/state.c:97-111`）重置 `PostedReadBatches` / `PostedWriteBatches` 时没有完成批次的 owner（重置函数在 `:9-50`），计数只在 `ControlSessionReleaseSlot`（`session/session.c:668-681`）里减，owner 不完成就永远减不到 0，关闭必然走到 abandon。

第 2 条是实现缺陷，不是设计必须。修掉它以后，abandon 只剩"miniport 真的没响应"一种情况。本轮已经修复：`DiskFreeQueuedState` 改为在 `InstanceLock` 内摘链、释放锁后完成 posted 批次的 owner（`pending.c:237-319`、`state.c:98-141`），cleanup 成功时计数能在预算内归零。

## 当前实现

`ControlAbandonAsyncSlotRequest`（`transport/slot/slot.c:228-257`）对 `CompletionState == 1` 的 slot 只清 `ActiveToken`，不完成 WDFREQUEST、不回池。缓冲随 IRP 一直有效，miniport 的迟到写落在有效内存上，迟到回调因 token 已清而成为空操作。

代价：

- 保留的 pending 请求没有最终释放者，file object 关不掉，KMDF 驱动正常卸载被挡住，只能重启。
- App 侧 overlapped IO 永不完成，AppKernel 按 `Abandoned` 策略保留盘对象和输出缓冲到进程退出。
- 上限是一个 session 的槽池 1024（`transport/runtime.c:6`），实际由在飞请求数决定。

改动前的行为是清 token 后以 `STATUS_CANCELLED` 完成请求，代价是 miniport 之后写已回收的系统映射，轻则蓝屏，重则静默改坏内核内存。

## 候选方案

| 方案 | 做法 | 代价 |
| --- | --- | --- |
| A 保留请求（当前） | 不完成 WDFREQUEST，缓冲随 IRP 有效 | 异常关闭后重装驱动要重启 |
| B 完成请求 | 恢复原行为 | 内核 use-after-free |
| C 会话级结果区 | 每会话分配一块结果区，KMDF 只锁一次，miniport 写到那里；单次请求只带命令和槽号 | 改 App、KMDF、SCSI 三端的数据面协议，回归面最大；abandon 时只泄漏一块会话级内存，IRP 正常完成，卸载可行 |
| D 每请求影子缓冲 | abandon 前换 KMDF 自持副本 | 写批热路径每次多一次最多 1 MiB 拷贝，副本与 miniport 写入有竞态 |
| E 只修触发条件 | 修 `PendingSlotCount` 缺陷，abandon 只留给真挂死 | 真挂死时仍要选 A 或 B |

## 建议顺序

1. 修 `PendingSlotCount` 缺陷，消除第 2 条触发条件。已完成（2026-12-03）。
2. 暂时保留方案 A，把"异常关闭的代价是有界泄漏加重启"写进 `protocols/driver-app/concurrency.md`。已完成。
3. 观察实际触发频率。若 VM 回归和日常使用中 abandon 基本不出现，A 足够。
4. 只有确认真挂死会发生、且重启不可接受时，再立项做 C。C 需要单独一轮设计：结果区大小、完成通知方式、App 侧读取时序。

## 审计原文与复核结论

审计 P1-3 的事实：关闭预算用完时，`ControlForceCompleteActive` 把活动 slot 逐个交给 `ControlForceCompleteAsyncSlotRequest`，后者调 `WdfRequestCompleteWithInformation` 完成 App 的 IOCTL。该 IOCTL 是 `METHOD_OUT_DIRECT`，输出缓冲就是 miniport 写 slot 结果的地方；请求完成后 I/O manager 回收 MDL 与系统映射，miniport 保存的 `KernelVa` 悬空，而触发 abandon 的前提正是这笔 I/O 还没结束。读槽事件（`read.c:377-386`）、写批 payload（`fill.c:74`）、事件槽（`slot.c:201-204`）都会继续写这个地址，且没有 `__try`。

审计给的三条建议：区分"已交给 miniport"和"未提交"的 slot，前者不完成 WDFREQUEST、连同请求有界泄漏、只清 token；或给输出缓冲保留一份有界泄漏的副本；若保留原取舍，把"预算用完可能写已释放缓冲"写进 `concurrency.md`。

复核结论：缺陷成立，但触发条件的表述要收窄。原文"abandon 本身就说明 miniport 没按时处理关闭"只覆盖超时；第二种是 cleanup 成功后 `PendingSlotCount` 不归零，此时读槽和事件槽已被 reset 清掉，确定性窗口只剩写槽——`fill.c:67` 释放 `WriteQueueLock` 之后 `:74` 才写 payload。复核同时确认 force 路径不是第三轮引入，`6f139f1` 只改了 slot 的所有权交接，没有动输出缓冲的生命周期。

## 引入提交

| 时间 | 提交 | 引入的内容 |
| --- | --- | --- |
| 2026-10-17 | `54dc5142` | 读批队列 `PostedReadBatches`，批结果写回 App 输出缓冲 |
| 2026-10-19 | `c8a9efb5` | 写批队列 `PostedWriteBatches`，payload 在队列锁外写 |
| 2026-11-20 10:00 | `e9b9950d` | 会话关闭统一入口、活动 slot 表与 abandon 路径；超时时完成剩余请求再放弃 miniport handle |
| 2026-11-20 14:39 | `e8766309` | 单个 CAS 决定完成者；abandon 与关闭共用 5 秒预算，detach 不返回就 abandon handle |
| 2026-12-02 | `04de8a90` | `DiskFreeQueuedState` 的重置形态：只重置队列，不完成 owner |
| 2026-12-03 | `6f139f1` | 第三轮重做 slot 所有权，没有处理输出缓冲的生命周期 |

缓冲与 IRP 的绑定从读批、写批入队时就存在，但"提前完成请求"这条路径由 `e9b9950d` 引入；在这之前没有代码会在 miniport 使用缓冲期间把它回收。

## 验收阶段确认的两个写路径窗口

两个窗口都不是本轮引入，验收时按同一类问题查出来，已由独立分析确认成立。

**窗口 A：`CompletePostedBatches == TRUE` 的路径提前完成 `InFlight > 0` 的写批。**

`pending.c:98-103` 无条件摘走 `PostedWriteBatches`，`:145-150` 直接 `DiskCompleteWriteBatch`，不检查 `InFlight`。调用方是 `control.c:273`（RemoveDisk）、`adapter.c:243/346`（TargetRemoved、ScsiUnitRemove）、`lifecycle.c:22`（abort/reset）。排水线程在 `fill.c:67` 释放锁后写 payload，`:95` 才回锁递减；TRUE 路径与它不共享锁，可以在 payload 写完前完成并 `DiskFree(batch)`。排水线程随后访问 `batch->InFlight`、可能再次完成同一 owner，形成池 UAF 与二次完成。

**窗口 B：cleanup 完成 `PendingWrites` 的 SRB 时排水线程仍在使用。**

`pending.c:77-97` 在 `WriteQueueLock` 内摘走 `PendingWrites`，`:128-143` 在 `DirectCopiesPending == 0` 时 `DiskCompleteWriteRequest`，引用归零即释放。排水线程从 `PendingWrites` 取请求时不加引用（`request.c:84-107`），`DirectCopiesPending` 只统计 DIRECT ACK 拷贝线程，排水不在这个语义里；排水在 `fill.c:74-83` 使用 `request->Srb->DataBuffer` 时，cleanup 可以完成 SRB 并释放请求。

两者的修法方向都是给"已占槽、payload 未落地"的片段显式归属：A 复用 `DiskDetachPostedBatchesLocked` 的规则，`InFlight != 0` 的批只摘链并置 `CancelRequested`，由最后一个排水线程完成；B 给排水片段增加引用或计数，cleanup 只有在 DIRECT ACK 拷贝和排水片段都归零时才完成请求。

两个窗口已在 2026-12-03 修复并复核闭合：写批摘除统一走 `DiskDetachWriteBatchesLocked`，`InFlight != 0` 只置取消标记；写请求增加 `DrainFragments` 计数与排水片段引用，所有终止路径统一按 `DirectCopiesPending == 0 && DrainFragments == 0` 决定完成权。剩余事项见下一节。

## 剩余事项

- **相邻生命周期竞态**：`DiskHandleRemoveAllDisks` 没有像 `RemoveDisk` / `CreateDisk` 那样使用 `LifecycleBusy`。如果在 `DiskDeactivateTarget` 之后、`DiskCompleteAllPending` / `DiskFreeQueuedState` 之前有并发 `CreateDisk` 复用同一 target，instance 0 的 sweep 和随后的队列 reset 会作用到新实例；新方案的引用与计数仍能保证内存安全，但新请求可能被队列 reset 丢掉。需要按生命周期协议单独判断。
- **adapter 卸载的等待前提**：`concurrency.md` 认为 `DiskFreeAdapterResources` 不会与排水线程并发，依据是关闭预算内 `PendingSlotCount` 归零才关 miniport 句柄。仓库内代码支持这条链，但 `HwFreeAdapterResources` 的调用时机属于 Storport 语义，需要 VM 确认。
- **运行时验证**：代码层已闭合，建议在 VM 上开 Driver Verifier（Special Pool、Pool Tracking），复跑"批量写 + RemoveDisk / 安全删除 / reset"，并在 `fill.c:74` 与 `:104` 之间临时加宽窗口，确认不再出现池访问违例或同一 owner 二次完成。
- **方案 C 未做**：是否把结果区提升到会话级，仍按上面"建议顺序"第 3、4 步决定。

## 依据

- `docs/progress/2026-12-03/第四轮审计.md` 的 P1-3 与 `〇之二、复核修正` 中对应段落。
- `docs/protocols/driver-app/concurrency.md` 的 abandon 语义一节。
- 代码位置：`windows/YumeDiskKMDF/YumeDiskKMDF/transport/slot/slot.c`、`transport/runtime.c`、`session/session.c`。
