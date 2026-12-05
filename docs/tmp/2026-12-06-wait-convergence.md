# 等待收束总表（2026-12-06）

全栈本地阻塞等待的覆盖面汇总。分区明细见同目录五/六份文档，本文件只做**跨区汇总**、**环总表**和**按根因的整改清单**。

## 0. 判据

**收束**：上游在有限步内**必然**把下游等待的条件推进为真，不依赖下游先归还下游正在等的东西（不存在等待环），也不依赖外部再做一个动作。

收束之后，下游只允许两类等待：

1. debug 构建有 fail-fast 预算，且能非阻塞看到卡在哪一阶段；
2. release 无界，但由上游干净性保证必然返回。

分类：**A** 上游已干净（缺预算/探针）；**B** 上游有缺陷（先修上游）；**C** 外部依赖必须超时或明确盲区；**D** no-return 契约。

排除项：网络侧已明确要求超时的等待（列在各区的 C 类里，不重复展开）。

## 1. 分区文档与计数

| 区域 | 文档 | 条数 | A | B | C | D |
| --- | --- | --- | --- | --- | --- | --- |
| 内核/驱动栈 | [`-driver.md`](./2026-12-06-wait-convergence-driver.md) | 52 | 33 | 6 | 9 | 4 |
| 用户态宿主 | [`-backend.md`](./2026-12-06-wait-convergence-backend.md) | 50 | 28 | 12 | 6 | 4 |
| 宿主进程 / YDDR 调用面 | [`-host.md`](./2026-12-06-wait-convergence-host.md) | 40 | 8 | 13 | 14 | 5 |
| YDDR 内部 | [`-yddr.md`](./2026-12-06-wait-convergence-yddr.md) | 14 | 12 | 0 | 2 | 1 |
| 服务端 | [`-server.md`](./2026-12-06-wait-convergence-server.md) | 37 | 25 | 5 | 4 | 3 |

计数口径：驱动栈的 B 类 6 条按根因去重是 5 个（`KM-L01` 与 `KM-10` 同源）。

## 2. 环总表（跨区）

### 2.1 当前仍然存在的环

| 环 | 位置 | 现在靠什么没死锁 | 归属 |
| --- | --- | --- | --- |
| X-5 SCSI `DiskWaitStopAck` ↔ AppKernel event worker 拆除 | SCSI / AppKernel | 3 秒超时 | B（超时兜底不是收束） |
| X-6 SCSI 媒体 worker 缺页 ↔ rundown 释放 / 线程 join | SCSI | 外部介质完成 | C |
| X-7 KMDF `ControlSessionTryOpen` 持 `SessionLock` 跨同步 detach ↔ watchdog / 控制入口 | KMDF | 无（挡住关闭选举） | B |
| X-8 AppKernel 心跳 join ↔ 同步 IOCTL 取消 | AppKernel / KMDF | 无（取消语义不可证明） | B |
| X-9 `REMOVE_DISK` 的 `DELETE_PENDING` 重试 ↔ KMDF watchdog close | AppKernel / KMDF | 心跳置 broken 或控制句柄关闭 | B（前提是 X-7/X-8 先修） |
| RING-1 tauri 退出线程 `shutdown_network` 抢 `network_client` 锁 ↔ `update_disk` 持锁等 `wait_for_binding` | tauri-client | 无 | B（硬环） |
| RING-2 rust-cli `nc` 持 `CliHost` 锁等绑定 ↔ reaper 等同一把锁 | rust-cli | 只有 close notice 早于 terminal_error 的窗口成立 | B（条件环） |
| R1 pause enqueue barrier ↔ session close barrier | gateway | 5 秒 `controlRequestBudget` | B |
| P1 lifecycle lane 上的 `SessionOpen`/`SessionDescribe` 无 deadline → 准入槽停摆 | gateway ↔ storer | 10 秒心跳 watchdog | B |
| BR-R1 commit 线程 ↔ 拆除线程 ↔ 会话关闭 | BackendRust / host-media | 无（唯一出口在 media Drop 之后） | B |
| BR-R2 AppKernel worker 回调 ↔ `AkRemoveDisk` join | AppKernel / host-media | 无 | B |
| BR-R3 adopted worker ↔ `NetworkMediaInner::drop` | host-media | 无 | B |
| BR-R4 Discard ↔ `Cache::drop` join | host-media | 无（Discard 刻意不关会话） | B |
| BR-R5 stop-pending report ↔ `media_copy_active` | BackendRust | 无 | B（条件） |
| BR-R6 `IoGate::pause` ↔ outbound normal 队列 | network-core | heartbeat 断链 | B（条件） |

### 2.2 靠顺序或契约打破的环（改一处顺序就复现）

| 环 | 位置 | 打破方式 |
| --- | --- | --- |
| X-1 `AkDiskRemove` 的 join ↔ SCSI pending 完成 | AppKernel / SCSI | “先 REMOVE_DISK、后 join” |
| X-2 `AkClose` 独占门 ↔ worker 回调里的 remove/create | AppKernel | SDK §8.5 禁止项（无运行时强制） |
| X-3 `AkClose` 独占门 ↔ pin 排空 | AppKernel | “先放门、再 `AkSessionWaitForFinalRef`” |
| X-4 KMDF drain ↔ SCSI sweep | KMDF / SCSI | “先 cleanup、再 drain” |

### 2.3 已闭合（历史）

| 环 | 闭合方式 |
| --- | --- |
| HR1 urgent 被暂停的 normal 帧饿死 | `f572e8cc` 删除 burst 让步 |
| HR2 storer renegotiate 等 `dataPending` 归零 ↔ close notice 同 lane ↔ 未启动 data task 等 close barrier | 当前工作区 close-aware 唤醒，`close_renegotiate_test.go` 覆盖 |

## 3. 按根因的整改清单

### RC-1 控制面取消语义不可证明（驱动栈，最高优先级）

KMDF 控制队列没有 `WdfRequestMarkCancelable`/取消处理，AppKernel 的 `CancelSynchronousIo` 不能证明能打断一个卡在 SCSI 的同步命令。它同时是 X-8、X-9 的上游，也是 `AkClose` 心跳 join 无界的根因。

- 修法：KMDF 控制路径给同步命令加可取消标记与取消例程；AppKernel 心跳线程改成可取消/可超时的等待循环；`AkSessionStopHeartbeat` 的 join 才有可证明的出口。
- 收益：X-8、X-9、`AkClose` 的心跳等待同时收敛。

### RC-2 业务锁被跨到无界等待里（宿主，硬环）

同一个模式在四处出现：**持锁 → 进入可能无界的等待**。

| 位置 | 锁 | 进入的等待 |
| --- | --- | --- |
| tauri `update_disk` | `Mutex<NetworkClientState>` | `renegotiate_compact` → `wait_for_binding`（RING-1） |
| tauri `DiskCatalogState` | `Mutex<DiskCatalogState>` | `cold_eject` / `save_client_state` / 网络重协商（HOST-26） |
| rust-cli `CliHost` | `Arc<Mutex<CliHost>>` | `cold_eject` / `context.close` / `nc renegotiate`（HOST-01/02，RING-2） |
| KMDF `ControlSessionTryOpen` | `SessionLock` | 同步 detach（X-7） |

- 统一修法：锁内只取快照 / 克隆 `Arc`（`OpenedNetworkDiskSession`、`DiskRuntime`、句柄），放锁后再做等待；等待完成后再重新取锁做提交。
- tauri `update_disk` 的改动量最小：`opened_session` 是 `Arc`，克隆后放锁即可。

### RC-3 会话级 close 路径没有阶段探针与预算（驱动栈）

`AkSessionClose`/`AkSessionRemoveAllDisksObject`/`AkSessionStopHeartbeat`/`AkSessionWaitForFinalRef` 全部不在 `appkernel-disk-wait` 探针范围内；`AkDiskCreate` 持共享门跨同步 `CREATE_DISK` 也没有阶段。release 挂起时只能看到“某个盘 Idle”。

- 修法：新增会话级阶段（`HeartbeatJoin` / `RemoveAllRetry` / `Sweep` / `SessionRetire` / `PinDrain`）+ 门等待可见性（谁在等门、持门者是谁、等了多久）+ 同步控制命令外层阶段；配套 debug 预算。

### RC-4 服务端 lifecycle lane 上的无界等待（服务端）

`SessionOpen`/`SessionDescribe` 用无 deadline 的 round trip 占住 lifecycle lane；pause enqueue barrier 不感知 close；`CompactRenegotiate` 先等 `dataPending` 再查 `Paused`；storer 明文 Hello 没有本地 deadline。

- 修法：这五条都不需要新协议字段，只要把无界等待换成“本地预算或状态判断推进”；修完后 R1/P1 才会真正消失。

### RC-5 预算尺度错位

| 位置 | 现象 |
| --- | --- |
| KM-11 | close 的 debug `RuntimeStop` 窗口 1 秒，同步命令 miniport 超时 3600 秒 |
| HOST-17/18 | `tests.shutdown()` 5 秒后仍继续 `diagnostics::shutdown` + `host.shutdown`，线程还持有同一个 `Arc<BackendContext>` |
| HOST-14/38 | `stop_with_cleanup_retry` 最坏 2×60 秒，`diag status` 缺 `attempts`/`elapsed_ms` |
| YD-1 | 快照 worker 的 join 没有 deadline，宿主的 60 秒只能观察不能中断 |

### RC-6 no-return 契约需要写死的地方

- AppKernel worker join（已有契约）、KMDF 关闭等待、YDDR 文件系统 I/O、服务端 `WaitSessionDataIdle`。

### RC-7 拆除顺序把“取消”放在了最后（用户态宿主，最严重的实现错误）

`remove` / `close` 的顺序是“先等 worker join、等 `media_copy_active`、等 `direct_writes`，再 `release_disk_media`，最后 media Drop 才 `session.close()`”。而**关闭会话是唯一能唤醒 `wait_for_binding` 的动作**：

- 提交线程在 `media_copy_active=true` 窗口内进 `write_at` → `wait_for_binding`（BR-R1）；
- 读 worker 卡在 `host_read_bytes` → 网络读（BR-R2）；
- adopted worker 持强 `Arc<NetworkMediaInner>` 跨 `write_adopted_direct`，`Inner::drop` 等强引用归零（BR-R3）；
- Discard 分支刻意不关会话，随后 `Cache::drop` 无界 join 卡在 `pending.recv` 的 flush worker（BR-R4）。

正确次序应该反过来：**拆除第一步先让会话进入不可用并唤醒所有绑定等待者**，再等 worker / 租约 / direct writes，最后 Drop。现在的实现次序把唯一的出口放在了最后一步。

### RC-8 租约超时后没有再次提交（数据完整性）

`MEDIA_LEASE_WAIT=2s` 到点后只记录、不重试提交，staging 里的记录永久 pinned，backlog 无法回收；3 秒后 `stage_write` 越过 limit **静默放行**。这不是等待问题，是超时分支处理错误，但由同一套“超时即放手”的思路引起，和 RC-2/RC-7 同源。

### RC-9 排空预算被前置调用废掉

host-media `drain_for_release` **先调 `ensure_usable()` 再算 deadline**；Auto 会话的 `ensure_usable()` → `wait_for_binding()` 本身无期限，5 秒排空预算从起点就失效（HM-01）。修法：先算 deadline，再把 deadline 传进 `ensure_usable`/`wait_for_binding`。

## 4. A 类探针/预算缺口（按层）

| 层 | 缺什么 |
| --- | --- |
| AppKernel | 会话级阶段、`LifecycleLock` 门等待、同步控制命令外层 |
| KMDF | `FileContext` 的可查询 CloseStage（OwnerWait / CleanupSend / InFlightDrain / SlotDrain / RuntimeStop / DetachHandle） |
| SCSI | `DiskShutdownMediaWorker`（StartEventWait / ThreadJoin）、`DiskReleaseDetachedStorage`（RundownWait）、`DiskShutdownFlushWorker` |
| BackendRust | `BackendWaitSnapshot`（stage/role/target/generation/started/elapsed/close_phase/creating/removing），`Inner` 与 `DiskRuntime` 各一个 lock-free `AtomicWaitSlot`，RAII guard 置位；`try_worst_wait_state()` 与 `AkQueryDiskWaitState` 取最大 elapsed；`yddr/product` 注册 `backend-wait` probe（5 秒控制/拆除、2 秒租约、3 秒 backlog） |
| host-media / network-core | `NetworkMediaDiagnosticHandle`（drain 阶段、`adopted_pending`、`sync_gate_held`、`worker_blocked`）；`DiskSessionDiagnosticSnapshot` 补 `io_gate_paused/active/waiters`、控制 lane owner/elapsed |
| rust-cli / tauri | `diag status` 补 `attempts`/`elapsed_ms`；短锁补 debug 持锁时长探针；`native_status()` 改 `try_lock` |
| YDDR | 快照 worker 的停止改成带 deadline；`snapshot_worker_stopped` 进 `diag status` |

## 5. 需要定夺的决策

1. **会话级探针是否扩 ABI**（`AkQuerySessionWaitState`）：不扩，close 卡住只能看日志；扩，能覆盖 RC-3 的四个阶段。
2. **KMDF 是否加可取消控制请求**（RC-1）：这是内核侧改动，量最大，但不做则心跳 join 和 close 的无界等待没有可证明出口。
3. **`Lifecycle = Closed` 的时机**（AK_SESSION D8）：现在 sweep 前就置 Closed，宿主可能看到 Closed 且 `DiskCount > 0`。
4. **非 owner `AkClose` 是否也等销毁完成**（D3）。
5. **BackendRust 线程 join 的有界性**：接受“异常硬挂”，还是超时后泄漏线程返回。
6. **YDDR 快照 worker 停止**：改成带 deadline 的停止 + 泄漏 join handle，还是维持 no-return。
7. **Discard 之后是否保留逻辑 session**（BR-R4）：现在的行为是“连接仍可用就保留 session，方便冷拔后直接重挂”，代价是 Discard 路径的 `Cache::drop` join 无出口。是要保留重挂能力，还是拆除即关会话、换取确定性？
8. **拆除第一步是否允许“先取消会话”**（RC-7）：这会改变 `release_disk_media` 的语义次序（先让会话不可用，再排空），属于行为变更，但它是 R1-R4 的共同出口。
9. **租约超时后的策略**（RC-8）：`MEDIA_LEASE_WAIT` 到点后是重试提交、转入失败状态，还是保持现状（pinned backlog + 越过 limit 静默放行）？现状会丢数据。

## 6. 与既有文档的关系

- 句柄化：[`2026-12-06-akdisk-handle-refactor.md`](./2026-12-06-akdisk-handle-refactor.md)、[`2026-12-06-aksession-handle-refactor.md`](./2026-12-06-aksession-handle-refactor.md)
- 网络：[`../protocols/network/client-gateway.md`](../protocols/network/client-gateway.md)、[`gateway-storer.md`](../protocols/network/gateway-storer.md)
- 测试：[`2026-12-05-vm-test-commands.md`](./2026-12-05-vm-test-commands.md)
