# YDDR 等待收束覆盖面（2026-12-06）

本文件是 `docs/tmp/2026-12-06-wait-convergence-driver.md`、`-backend.md`、`-host.md`、`-server.md` 之外的第五份分区文档，由主会话直接统计（YDDR 目录另派子代理时反复触发内容策略 400，改为手工审计）。

范围：`windows/yddr/src/**`。只统计**本地互相并发调用的阻塞等待**，网络侧需要显式超时的等待不在本文件。

## 0. 收束定义

上游产出干净行为：上游在有限步内**必然**把下游等待的条件推进为真，不依赖下游先归还下游正在等的东西（不存在等待环），也不依赖外部再做一个动作。

收束之后，下游只允许两类等待：

1. debug 构建有 fail-fast 预算，且 YDDR probe 能非阻塞看到卡在哪一阶段；
2. release 无界，但由上游干净性保证必然返回。

分类：**A** 上游已干净；**B** 上游不干净（先修上游）；**C** 外部依赖必须超时；**D** no-return 契约。

## 1. 结论摘要

| 分类 | 数量 | 条目 |
| --- | --- | --- |
| A | 12 | YD-2 ~ YD-13 |
| B | 0 | — |
| C（外部 I/O） | 2 | YD-1 的文件系统部分、YD-12 |
| D | 1 | YD-1 的 join 部分 |

- **死锁环：0 条。** YDDR 的跨线程等待全部是单向的“宿主/诊断线程 → collector/worker → 文件系统”，没有回到等待方的边。
- **无界链：1 条。** `SessionStore::drop` → `SnapshotWorker::shutdown` → `join.join()` → 文件系统；中间没有任何 deadline。
- **前提约束：1 条。** `BridgeState` 的 Mutex 在钩子线程上跨 `record()` 持有，其有界性完全依赖 recorder 入队保持非阻塞（`try_send`）。这条约束目前没有任何断言保护。

整体判断：YDDR 自己的线程模型是这套栈里最干净的——所有生命周期等待都带 `deadline`，跨线程通道全部 `recv_timeout`，背压全部 `try_send` 丢弃计数。真正的问题只有一条：**快照 worker 的 join 是唯一没有 deadline 的等待，而且是第二轮审计（`d27ffcd6`）引入的**。

## 2. 等待链（无环，列出深度）

```text
宿主 diag stop（rust-cli/tauri 60s lifecycle deadline）
  -> CollectorHandle::wait_for_exit      recv_timeout(deadline)          [YD-2]
  -> collector 线程 SessionStore::drop
  -> SnapshotWorker::shutdown
  -> join.join()                         无 deadline                      [YD-1]
  -> 快照 worker: recv() 排水 <=16 个 job
  -> write_snapshot / prune_snapshots    文件 I/O 无超时                   [YD-12]
  -> 文件系统（外部）
```

宿主的 60s 只能**观察**这条链没有返回，不能让链停下：超时后 `CollectorHandle` 报 `Timeout`，collector 线程与快照 worker 一起泄漏，session 目录停在未完成状态。

## 3. 逐条明细

### [YD-1] 快照 worker 的 shutdown join 没有 deadline
- 位置：`store/session.rs`，`SnapshotWorker::shutdown`，由 `SessionStore::drop` 调用（collector 线程内）
- 等待形态：`JoinHandle::join()`
- 下游：`SessionStore::drop` → collector 线程 → 宿主 `diag stop`
- 上游：快照 worker 线程 `run_snapshot_worker`；`drop(sender)` 后 `recv()` 返回 `Err` 退出
- 上游是否干净：**工作有界，时间无界。** 队列 `bounded(16)`，每个 job 的写入被 `snapshot_max_bytes` 限制，panic 被 `catch_unwind` 兜住，所以“最多处理 16 个 job 后退出”是成立的；但单个 job 的 `write_snapshot` / `prune_snapshots` / `fs::remove_dir_all` 都是同步文件 I/O，没有超时。文件系统挂死（网络盘、坏卷）时 join 永不返回。
- 当前兜底：外部只有宿主的 60s lifecycle deadline 能**观察**；YDDR 内部没有 probe，也没有 budget
- 历史：`d27ffcd6`（第二轮审计修复）引入 `self.snapshot.shutdown()`，从此存在；此前从未有过超时
- 归属：**D（join 部分）+ C（文件系统部分）**。建议：把 `shutdown` 改成“发送关闭命令 + `recv_timeout(deadline)` 等 worker 自报退出 + 超时则泄漏 join handle 并记 `snapshot_failed`”，join 本身不再承担时间语义；同时在 `diag status` 里暴露 `snapshot_pending`（已有）与 `snapshot_worker_stopped`

### [YD-2] collector 停止等待
- 位置：`runtime/recorder/collector.rs`，`CollectorHandle::wait_for_exit` / `send_control`
- 等待形态：`crossbeam recv_timeout` / `send_timeout` + 退出后的 `join.join()`
- 下游：`diag stop` / `shutdown`
- 上游：collector 线程在收到 `Abort` 后走 `SessionStore::finish` 并发送 `CollectorExit`
- 上游是否干净：**条件性。** 控制通道和结果通道都有 deadline；但收到 exit 之后的 `join.join()` 依赖“线程发完就返回”，而线程在发 exit 之前已经做完所有写盘工作，所以 join 实际上是形式上的。真正的风险在 `SessionStore::drop` 里的 YD-1。
- 当前兜底：调用方传 deadline（`Manager::lifecycle_deadline`）
- 历史：`2e190496`（bounded diagnostic collector）引入，一直带 deadline
- 归属：**A**

### [YD-3] 诊断会话切换门
- 位置：`runtime/transition.rs`，`TransitionGate::acquire_until`
- 等待形态：`Mutex` + `Condvar::wait_timeout(deadline)`
- 下游：`Manager::start` / `stop` / `shutdown`
- 上游：持门者完成 start/stop 后 `Drop` 置 `busy=false` 并 `notify_all`
- 上游是否干净：是。持门者自己的每一步都被同一个 deadline 检查（`start_under_transition` / `stop_under_transition` 里多次 `Instant::now() >= deadline`）
- 当前兜底：deadline，返回 `TransitionTimedOut`
- 历史：`2e190496` 之后逐步收敛到 deadline 模型
- 归属：**A**

### [YD-4] 诊断会话 lease 排空
- 位置：`runtime/session.rs`，`SessionGate::wait_for_drain`
- 等待形态：`Mutex` + `Condvar::wait_timeout(deadline)`，驱动是 `in_flight` 计数
- 下游：`stop` 关闭会话
- 上游：每个 `DiagnosticSessionLease` 的 `Drop` 调 `leave()`，计数归零时 `notify_all`
- 上游是否干净：是。lease 持有期间只做 `try_send`（见 YD-9），不会阻塞等待其他资源
- 当前兜底：deadline
- 历史：`2e190496`
- 归属：**A**

### [YD-5] process provider 退出等待
- 位置：`process/provider.rs`，`receive_before` / `stop_worker`
- 等待形态：`mpsc::recv_timeout(remaining)`
- 下游：provider 的 `stop` / `shutdown`
- 上游：采集线程收到停止命令后发送 `exit`
- 上游是否干净：是。采集线程的每次 `WaitForSingleObject`/采样之间都检查停止标志
- 当前兜底：deadline + `WaitError::Timeout`
- 历史：`0983785b`（process stack and memory observation）
- 归属：**A**

### [YD-6] process sampler 的采样节拍等待
- 位置：`process/sampler/mod.rs`，`Condvar::wait_timeout(requested, interval)`
- 等待形态：条件变量定时等待
- 下游：sampler 线程自身
- 上游：定时器
- 上游是否干净：是。定时等待一定返回，`ready.send(())` 在开始采样前完成
- 当前兜底：interval（本来就是有界的）
- 历史：`0983785b`
- 归属：**A**

### [YD-7] incident worker 的完成等待
- 位置：`runtime/incident/coordinator.rs`，`receive_before`
- 等待形态：`crossbeam recv_timeout(deadline)`
- 下游：`IncidentCoordinator::shutdown`
- 上游：worker 线程 `catch_unwind` 后发送 `WorkerExit`
- 上游是否干净：是
- 当前兜底：deadline，超时返回明确错误文本
- 历史：`4cc4e69f` / `d5510a26`
- 归属：**A**

### [YD-8] incident worker 的正常队列轮询
- 位置：`runtime/incident/worker.rs`，`normal.recv_timeout(EXPIRATION_POLL)`
- 等待形态：定时轮询
- 下游：worker 线程
- 上游：定时器 + 发送方
- 上游是否干净：是
- 当前兜底：`EXPIRATION_POLL`
- 历史：`4cc4e69f`
- 归属：**A**

### [YD-9] recorder 入队（背压）
- 位置：`runtime/recorder/queue.rs`，`try_send` / `try_send_incident`，`Mutex<VecDeque>`
- 等待形态：**非阻塞**，满则丢弃并计数
- 下游：`SessionRecorder::record_event` 的调用方（宿主线程、钩子线程、worker）
- 上游：不适用——没有等待
- 上游是否干净：是（设计上就用丢弃代替背压）
- 当前兜底：`enqueued` / 丢弃计数进入 `SessionStatistics`
- 历史：`93158f24` 起一直是非阻塞
- 归属：**A**，但它是 YD-11 的前提

### [YD-10] diagnostic hub 的会话读取
- 位置：`runtime/hub.rs`，`try_enter` / `try_enter_generation`，`RwLock::try_read`
- 等待形态：**非阻塞**，取不到就返回 `None`
- 下游：所有 `record_event` 调用方
- 上游：不适用
- 上游是否干净：是
- 当前兜底：无（设计为可丢弃）
- 历史：`2e190496`
- 归属：**A**

### [YD-11] WinAPI bridge 的 Mutex 跨 record 持有
- 位置：`winapi/bridge.rs`，`BridgeState::record_coverage` / `BridgeSession::record`
- 等待形态：`Mutex`，在**被钩住的应用线程**上持有
- 下游：WinAPI 钩子回调（任意应用线程）
- 上游：`stop()` 才会拿同一把锁，且是短临界区
- 上游是否干净：**条件性。** 现在之所以有界，是因为 `SessionRecorder` 的入队全部是 `try_send`（YD-9），拿锁期间不做任何阻塞操作。一旦有人把 recorder 改成阻塞入队或同步写盘，这里立刻变成“应用线程在钩子里无限阻塞”。
- 当前兜底：无
- 历史：`winapi` provider 加入时引入
- 归属：**A（带约束）**。建议在 `SessionRecorder` 上写明“入队必须非阻塞”的类型级/文档级约束，并在 bridge 里加 debug 断言的耗时检查
### [YD-12] store 的文件 I/O 等待
- 位置：`store/session.rs`（`finish` 的 `flush` / `sync_all` / `replace_manifest` / `sync_directory`、`rotate_event_file`、`evict_shards`）、`prune_snapshots`
- 等待形态：同步文件 I/O
- 下游：collector 线程、快照 worker
- 上游：文件系统
- 上游是否干净：**否（外部）**。没有超时，也不能有——写盘超时后不知道写到哪
- 当前兜底：无，靠宿主的 deadline 观察
- 历史：`93158f24` 起
- 归属：**C（本地外部 I/O）**。写进契约：文件系统挂死时 YDDR 的停止只能被观察、不能被中断；这不是缺陷，是取舍

### [YD-13] 测试/诊断用的显式保持
- 位置：`hold.rs`，`thread::sleep(config.duration)`
- 等待形态：显式 sleep
- 归属：**A**（刻意）

## 4. 行动计划

1. **YD-1（唯一的真实缺陷）**：`SnapshotWorker::shutdown` 改成带 deadline 的停止——发送关闭命令、`recv_timeout` 等 worker 自报退出，超时后泄漏 join handle 并把剩余 job 计入 `snapshot_failed`。这样 join 不再承担时间语义，外部 deadline 才真正有出口。
2. **YD-11 的约束**：在 `SessionRecorder` 上把“入队非阻塞”写成文档级契约，并在 `BridgeState` 加 debug 下的耗时断言。
3. **YD-12 写进契约**：`docs/projects/yddr/runtime.md` 明确“文件系统挂死时停止只可观察、不可中断”。
4. **诊断面**：`diag status` 已有 `BudgetRegistryStatus`；把 `snapshot_pending` / `snapshot_worker_stopped` 一起暴露，YD-1 超时才能被看到。
