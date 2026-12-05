# 用户态宿主后端等待收束覆盖面（2026-12-06）

本文件统计 `windows/BackendRust/src/**`、`windows/host-media/src/**`（含
`network/`）与 `windows/network-core/src/**` 中**本地互相并发调用产生的阻塞等待**，
逐条追溯上游是否已经干净收束。

- 只做只读统计，不改代码、不跑构建。
- 不深入 `windows/rust-cli/src/**` 与 `windows/tauri-client/src-tauri/src/**`；
  宿主层等待见 [`2026-12-06-wait-convergence-host.md`](./2026-12-06-wait-convergence-host.md)。
- 不深入 `windows/AppKernel`、`windows/YumeDiskSCSI`、`windows/YumeDiskKMDF`；
  只在“BackendRust 调用它时会不会返回”这一层引用其公开契约，驱动侧等待见
  [`2026-12-06-wait-convergence-driver.md`](./2026-12-06-wait-convergence-driver.md)。
- `cache` crate 不在本文件范围；`Cache::flush_and_wait` / `Cache::drop` 只在
  host-media 调用它的边界上记录，cache 内部等待另见 cache 文档。
- 行号一律不写；位置只写到路径 + 模块/函数。

## 0. 收束判据与分类

上游产出干净行为：上游在有限步内**必然**把下游等待的条件推进为真，不依赖下游先归还
下游正在等的东西（不存在等待环），也不依赖外部宿主/用户再做一个动作。

收束之后，下游只允许两类等待：

1. debug 构建有 fail-fast 预算，且 YDDR probe 能非阻塞看到卡在哪一阶段；
2. release 无界，但由上游干净性保证必然返回。

分类：

- **A**：上游已干净；等待可以保留无界，只需补 debug 预算 + YDDR probe 覆盖；
- **B**：上游不干净（有缺陷）；必须先修上游；
- **C**：外部/网络/文件系统依赖，需要显式超时或明确记录；只记录，不深挖；
- **D**：no-return 契约；收不干净就不返回，必须写下契约。

本文件把“锁获取”也当作等待：一个 `Mutex::lock()` / `RwLock::read()` 如果可能排在
一个无界临界区后面，它和 Condvar 等待没有区别。`try_lock` / `try_read` 的诊断路径
不计入阻塞等待，只在锁图里登记。

## 1. 结论摘要

| 分类 | 数量 | 条目 |
| --- | --- | --- |
| A | 28 | BR-01/03/08/11/13/14/15、HM-02/03/04/06/11、NC-02/04/05/06/07/08/09/10/11/12/14/15/17/18/19/20 |
| B | 12 | BR-02/04/05/06/09/10/12/16/17、HM-01/05/07 |
| C | 6 | HM-08/09、NC-01/03/13/16 |
| D | 4 | BR-07/18/19、HM-10 |
| 合计 | 50 | 19 条 BackendRust、11 条 host-media、20 条 network-core |

- **等待环 6 条**：R1-R4 在无外部恢复时没有本地出口；R5-R6 是条件环，本地存在出口
  但没有探针能看到“正在环里”。链条见第 2 节。
- **最关键的结论不是“某一把锁没超时”，而是关闭会话的次序被写反了。**
  `docs/projects/rust-cli/network.md#数据面超时边界` 与
  `docs/projects/driver/README.md#停机与拆盘边界` 都把“关闭会话”定义为唤醒在途
  数据面 I/O 的唯一出口；但 BackendRust 的 `remove` / `close` 先等 `AkRemoveDisk`
  的 worker join、先等 `media_copy_active`，而能关闭会话的 `NetworkMedia::drop`
  要等这些等待返回之后才发生。网络盘在链路失效或对端停答时，拆除路径因此互相等。
- **第二个结构性问题是 `NetworkMediaInner` 的强引用。** adopted worker 在进入网络
  写之前 `Weak::upgrade()` 出一个强 `Arc<NetworkMediaInner>`，并跨
  `write_adopted_direct` 一直持有。能调用 `session.close()` 的
  `NetworkMediaInner::drop` 必须等强引用归零，于是 worker 等会话、会话等 worker。
- **第三个问题是预算放错了位置。** `drain_for_release` 在计算 deadline **之前**
  调用 `session.ensure_usable()`；Auto 会话的 `ensure_usable` 会进无期限的
  `wait_for_binding`，5 秒排空预算从一开始就不约束这一步。
- **BackendRust 目前没有任何本地等待阶段快照。** 现有
  `appkernel-disk-wait` probe 只覆盖 AppKernel 内部（RemoveDisk 重试、两次 join、
  会话 sweep），不覆盖 `media_copy_active`、`direct_writes`、staging backlog、
  commit 租约、close owner、signal/commit join、adopt 两阶段。`docs/projects/driver/testing.md`
  写“BackendRust 在 `AkRemoveDisk` 前后写阶段文件”，仓库里没有对应实现。
- **锁被持有跨到无界 FFI** 的位置集中在 BackendRust 的 AppKernel 控制命令：
  `open()` 持 `session` 锁跨 `AkOpen`，`notify_managed_disk_data_changed_with` 与
  `report_managed_disk_staging_adopted` 持 `runtime.read()` 跨
  `AkNotifyDiskDataChanged` / `AkReportStagingAdopted`。AppKernel 的
  `AkProtocolSendMessage` 用 `GetOverlappedResult(..., TRUE)` 无限等，所以这些锁
  的获取等待同样无界，进而挡住 `remove_disk_runtime` 的 `runtime.write()`。

覆盖面说明：

- 已覆盖的等待形态：`Mutex` / `RwLock` / `Condvar` 获取与等待、`join()`、
  mpsc / sync_channel 收发与背压、`recv_timeout`、租约排空
  （`media_copy_active` / `direct_writes` / `media_readers`）、`removing` 轮询、
  `sleep` 重试、`SyncGate`、adopted 队列、cache flush 与 staging direct write 的
  相互等待、网络媒体 close/drain、重连与重协商、TLS/Hello 预算。
- 不构成本文件条目的：纯诊断 `try_lock` / 原子读取、测试里的 `join`、
  进程退出时不 join 的 detached 线程（只在 D 契约里写）。

覆盖面核对（必覆盖形态 → 条目）：

| 等待形态 | 条目 |
| --- | --- |
| `Mutex` / `RwLock` 获取与嵌套 | BR-01/02/14/15/16/17、HM-09/11、NC-10/16/17、附录 A |
| `Condvar` 等待 | BR-01/10、HM-02/03/06、NC-05/06/08/09/12/14/15 |
| `join()` | BR-03/04、HM-07（跨 `Cache::drop`） |
| channel 收发 / 背压 | BR-04、HM-06、NC-03/18/19/20 |
| 有界队列背压 | BR-10、NC-05/06/07、HM-06 |
| 租约 / 引用计数排空 | BR-06/07/12/13/19、HM-05（强 `Arc`） |
| 轮询循环 | BR-05/06/08/11、HM-02 |
| `sleep` 重试 | BR-05、HM-06、NC-02 |
| `Arc` 弱引用升级 | HM-05（唯一跨阻塞调用持强引用的升级）；其余 `Weak::upgrade` 只用于日志/过滤，不等待 |
| 同步 netpoll / TLS 握手 | NC-01/19 |
| `SyncGate` | HM-02/03 |
| adopted 队列 | HM-04/05/06、R3 |
| cache flush 与 staging direct write 互等 | HM-02/03/04/05、R4 |
| 网络媒体 close / drain | HM-01/02/07、R4 |
| 重连与重协商 | NC-08/09/10/12/13/14/15、R6 |
| TLS / Hello 预算 | NC-01 |

## 2. 等待环清单

### R1：commit 线程 ↔ 拆除线程 ↔ 会话关闭（硬环）

```text
[commit thread]
  commit_disk_runtime_staging
    runtime.try_write(): media.instance.take(), media_copy_active = true
    -> media.write_locked()
       -> NetworkMediaInner::write_locked
          -> cache.write_locked / DiskSession::write_at
             -> ensure_usable -> wait_for_binding       无期限
    -> runtime.write(): 放回 media，media_copy_active = false   ← 到不了

[BackendRust control thread: remove / close]
  release_disk_media
    -> wait_for_media_instance: 等 media_copy_active == false   无期限
  close_inner
    -> join(commit_thread)                                       无期限
  remove_disk_runtime
    -> 第二个 remover 在 removing 轮询上等第一个 release 返回   无期限

[唯一能唤醒 wait_for_binding 的路径]
  NetworkMedia::drop -> NetworkMediaInner::drop -> session.close()
  ↑ 但 drop 发生在 release_disk_media 返回 media 之后
```

- 环的边：
  1. commit 线程等会话绑定（`wait_for_binding`）；
  2. 拆除线程等 commit 线程归还 media 实例（`wait_for_media_instance`）或等它退出
     （`join(commit_thread)`）；
  3. 会话关闭等 media 实例被 drop，而 drop 要等拆除线程先拿到实例。
- 没有本地出口：心跳能让 `pending.recv()` 失败，但 `should_retry_after_disconnect`
  会 `continue` 到 `wait_for_binding`，不会让 commit 返回；只有 `session.close()`
  会让 `wait_for_binding` 返回 `SessionUnavailable`。
- 触发条件：网络盘在链路断开、对端停答、或 Auto 会话在重连中执行 remove/close。
  终端（terminal）会话会直接返回错误，不构成环。
- 位置：`BackendRust/src/runtime/staging.rs` `commit_disk_runtime_staging` /
  `wait_for_media_instance`；`BackendRust/src/runtime/disks.rs` `release_disk_media`；
  `BackendRust/src/runtime/lifecycle.rs` `close_inner`；
  `host-media/src/network/media.rs` `write_locked` / `Drop`；
  `network-core/src/disk_session/session.rs` `ensure_usable`；
  `network-core/src/reconnectable_session/session.rs` `wait_for_binding`。

### R2：AppKernel worker 回调 ↔ `AkRemoveDisk` ↔ 拆除线程 ↔ 会话关闭（硬环）

```text
[AppKernel read worker thread]
  host_read_bytes
    -> read_lock_when_media_is_ready (见 BR-11)
    -> media.read_locked()
       -> NetworkMediaInner::read_locked
          -> cache.read_locked / DiskSession::read_at
             -> wait_for_binding / pending.recv              无期限

[BackendRust control thread: remove]
  remove_disk_runtime -> AkRemoveDisk
    -> AkDiskStopWorkers -> join(read/write/event worker)        无期限
  release_disk_media（在 AkRemoveDisk 返回之后才执行）
    -> drop(media) -> session.close()
```

- 环的边：拆除线程等 AppKernel join worker；worker 在宿主读回调里等网络会话；
  会话关闭要等 media drop；media drop 在 join 之后。
- 与 R1 同一根因，只是阻塞线程从 commit 线程换成 AppKernel 的读/写 worker。
  `host_stage_write` 的 3 秒 backlog 上限是一条有界边，但
  `host_read_bytes` / `read_lock_when_media_is_ready` 是无界的。
- 产品路径：应用“拔出”按钮、删除网络盘、失效清理都只拆 target，不注销
  Auto 会话（`docs/projects/tauri-client/network.md`：主动拔出保持 Auto logical
  session 常驻），所以 media drop 之前没有别的线程会关闭会话。
- 位置：`BackendRust/src/runtime/callbacks.rs` `host_read_bytes`；
  `BackendRust/src/runtime/disks.rs` `remove_disk_runtime`；
  `AppKernel/src/disk/lifecycle/lifecycle.c` `AkDiskRemove` / `AkDiskStopWorkers`；
  `host-media/src/network/media.rs` `read_locked`；
  `network-core/src/disk_session/data_plane.rs` `read_at_once`。

### R3：adopted worker ↔ `NetworkMediaInner::drop`（硬环，泄漏/迟到写）

```text
[host-media adopted worker]
  run_adopted_worker
    Weak<NetworkMediaInner>::upgrade() -> 强 Arc<NetworkMediaInner>（跨下面全部）
    -> sync_gate.lock()
    -> write_adopted_direct
       -> DiskSession::write_at -> wait_for_binding          无期限

[media release path]
  NetworkMedia::drop
    -> drain_for_release（Adopt 超时 / Discard 立即成功）
    -> Arc<NetworkMediaInner> 字段 drop：引用计数 > 0（worker 持有一个）
       -> NetworkMediaInner::drop 不执行
          -> session.close() 不执行
```

- 环的边：worker 等会话绑定；能让 `wait_for_binding` 返回的 `session.close()`
  只在 `NetworkMediaInner::drop`；`Inner::drop` 要等 worker 放弃强引用；worker
  只有在网络调用返回之后才会放弃。
- 后果不只是线程泄漏：Discard 不会让 worker 立刻退出（`stop` 只在队列空时检查），
  Adopt 的队列还会在旧会话恢复后继续把已弹出盘的记录写到远端，可能和新挂载的
  同盘写冲突。worker 退出后 `pending` 计数不归零，队列随 `Inner` 一起泄漏。
- 位置：`host-media/src/network/adopted.rs` `run_adopted_worker` / `ensure_worker`；
  `host-media/src/network/media.rs` `Drop for NetworkMediaInner`。

### R4：Discard 的 `Cache::drop` join ↔ 被跳过的 `session.close()`（硬环，外部触发）

```text
[NetworkMedia::drop, discard_pending = true]
  drain_for_release: 立即 release_drained = true，不检查 cache 是否静止
  NetworkMediaInner::drop:
    discard_pending && session.is_connection_alive()
      -> 不调用 session.close()（为了保留可重挂的 Auto 会话）
    drop(cache) -> cache::Cache::drop -> join(flush workers)    无期限

[cache flush worker]
  DiskSessionAtIo::write_at
    -> ensure_usable（会话活着时立即返回）
    -> send_request + pending.recv()                            无期限
```

- 环的边：`Cache::drop` 等 flush worker；flush worker 等远端响应或会话关闭；
  会话关闭被 Discard 分支显式跳过（连接仍“活着”时）。心跳只在传输层失效时
  才让 `pending.recv()` 失败；TCP 活着而对端不答时，心跳成功，请求永远悬着。
- 触发条件：冷拔/退出时连接在、但 storer 停答；或者 `is_connection_alive()`
  与 `ensure_usable()` 之间出现短暂不一致（见 HM-01）。
- 位置：`host-media/src/network/media.rs` `drain_for_release` /
  `Drop for NetworkMediaInner`；`cache/src/cache/lifecycle.rs` `Drop for Cache`；
  `network-core/src/disk_session/data_plane.rs` `write_at_once`。

### R5：stop-pending 的 report FFI ↔ `media_copy_active` ↔ 拆除（条件环）

```text
[event poll thread]
  settle_stop_pending -> take_managed_disk_staging
    media.instance.take(), media_copy_active = true
    -> report_managed_disk_staging_adopted
       runtime.read() + AkReportStagingAdopted
          -> AkProtocolSendMessage -> GetOverlappedResult(..., TRUE)   无期限
    -> finish：media.adopt_pending 之后才清 media_copy_active

[拆盘 / close thread]
  release_disk_media -> wait_for_media_instance（等 media_copy_active == false）
```

- 环的边：`report` 不返回 → `media_copy_active` 不清 → 拆除的 release 不返回；
  而 `report` 的控制命令要经过 KMDF/SCSI，如果该控制通道正被同一次弹出/拆除
  占住，就形成条件环。
- 位置：`BackendRust/src/runtime/disks.rs` `settle_stop_pending_with` /
  `PendingAdoption::finish` / `report_managed_disk_staging_adopted`；
  `AppKernel/src/protocol/message/message.c` `AkProtocolSendMessage`。

### R6：`IoGate::pause` ↔ outbound 队列 ↔ 心跳（条件环，有本地出口）

```text
[renegotiate caller]
  DiskSession::renegotiate -> io_gate.pause(): 等 active == 0          无期限

[data thread]
  io_gate.enter(): active += 1
  -> send_request -> outbound.enqueue_data -> Condvar wait           无期限
     （normal 队列容量 64，没有 deadline）

[io driver]
  try_next 只在 socket writable 时排空；socket 停写时不推进

[heartbeat loop]
  recv_timeout(5s) -> handle_disconnect -> outbound.close -> notify_all   ← 本地出口
```

- 环的边：pause 等数据线程离开编码段；数据线程等 outbound 队列有空位；队列
  只有 io driver 能排空。心跳 5 秒超时会关连接并 `notify_all`，所以这条环有
  本地出口，但出口是否在跑、当前卡在哪个阶段，没有任何快照。
- 位置：`network-core/src/disk_session/mod.rs` `IoGate`；
  `network-core/src/disk_session/session.rs` `renegotiate`；
  `network-core/src/gateway_connection/outbound.rs` `enqueue_until_with_meta`；
  `network-core/src/gateway_connection/loops.rs` `start_heartbeat_loop`。

## 3. 逐条明细

### 3.1 BackendRust

### [BR-01] 第二个 close 调用者在 CloseGate 上等 owner 收尾

- 位置：`windows/BackendRust/src/runtime/lifecycle.rs` `BackendContext::close`；
  `windows/BackendRust/src/runtime/model.rs` `CloseGate` / `CloseOwnerGuard`
- 等待形态：`Mutex` + `Condvar::wait`（无期限）
- 下游：第二个 `close()` 调用者（宿主关闭线程、事件线程、退出路径）
- 上游：第一个 close 调用者持有 `CloseOwnerGuard`；正常返回或 panic 时
  `Drop` 都会把 `phase` 置 `Closed` 并 `notify_all`
- 上游是否干净：**是（自身结构干净）。** `CloseOwnerGuard` 的 Drop 是唯一的
  状态推进点，无论 `close_inner` 从哪条路径返回都会唤醒等待者。真正的风险是
  owner 自己卡在 BR-04/BR-05/BR-06：owner 不返回，phase 永远停在 `Closing`，
  第二关闭者也就无界。所以这条等待的干净性依赖 close 主链的 B 项先修。
- 当前兜底：都没有；宿主侧 lifecycle deadline 只能**观察**，不能解开这个
  Condvar。没有 YDDR probe 能区分“close 在 join signal”“close 在 join commit”
  还是“close 在等 media 实例”。
- 历史：`ae0281c6`（第四轮审计）引入单一关闭 owner 与 `CloseGate`；`5505f72f`
  修 `open()` / `CloseOwnerGuard` 的 phase 竞态（第五轮 R5-BR-P1-1）。从引入起
  就没有期限；第四轮审计只讨论了“谁等谁”，没有讨论 owner 卡死后第二关闭者
  的去向。
- 归属：**A（自身）+ 依赖 B。** 补 `close_wait_owner` 阶段快照；在此阶段超过
  预算时记录 owner 当前子阶段（signal join / commit join / remove / media
  drain），否则只能看到“有人在等 close”。

### [BR-02] `create_gate` 被持有跨 `AkCreateDisk`

- 位置：`windows/BackendRust/src/runtime/disks.rs` `try_create_managed_disk`；
  `windows/BackendRust/src/runtime/lifecycle.rs` `close_inner`
- 等待形态：`Mutex` 获取（`create_gate`），持锁跨 AppKernel 控制调用
- 下游：并发建盘、受控关闭（`close_inner` 先取 `create_gate` 再拆盘）
- 上游：`AkCreateDisk` 返回。AppKernel 内部走
  `AkProtocolCreateDisk` -> `AkProtocolSendMessage` -> `GetOverlappedResult(..., TRUE)`，
  对控制 IOCTL 是无限等待；同一次 create 还持 session 共享生命周期门
- 上游是否干净：**否。** 控制命令没有截止时间；KMDF/SCSI 控制通道卡住时
  create 不返回，close 在 `create_gate` 上永远等。`AkCreateDisk` 的失败路径
  也可能先发 `REMOVE_DISK`，同样是无界控制调用。
- 当前兜底：都没有；AppKernel `AkQueryDiskWaitState` 没有 create 阶段
  （只有 RemoveDisk 重试、两次 join、回调排空、sweep、teardown）
- 历史：`create_gate` 由 `5505f72f` 引入，用来串行建盘与受控关闭；`f572e8cc`
  补了 `creating` 状态与门内读 session。B6（门外读 session）已按
  `docs/tmp/2026-12-06-akdisk-handle-refactor.md` §2.4 修正，但“门跨 FFI”
  这一层没有改。
- 归属：**B。** 门应只保护 map 插入/摘除和 session 快照，不跨控制调用；
  或者把 `AkCreateDisk` 改成可取消/有控制预算。修之前，create 卡住会连带
  close 卡住，是 R1/R2 之外的第三个无界入口。

### [BR-03] close / 进程退出 join signal 线程

- 位置：`windows/BackendRust/src/runtime/lifecycle.rs` `close_inner` /
  `shutdown_for_process_exit`；`windows/BackendRust/src/runtime/dispatch.rs`
  `run_signal_loop`
- 等待形态：`JoinHandle::join()`
- 下游：close / `BackendContext::drop`
- 上游：signal 线程检查 `stop`、`session == 0`、`AkPollResponse` /
  `AkPollSessionNotice` 返回 `NOT_FOUND` 后退出；空闲时 `AkWaitResponse` 以
  `EVENT_WAIT_POLL_MS = 100 ms` 为上限
- 上游是否干净：**是。** 每轮循环开头看 `stop`；最长阻塞是 100 ms 的
  `AkWaitResponse`；`enqueue_commit` 走无界 mpsc，`send` 本身不阻塞。close
  在 join 前已经 `SetEvent(stop_event)`。除非 signal 线程在某个锁上被永久
  卡住（本文件没有这样的路径），join 在有限时间内返回。
- 当前兜底：没有 probe；预期 < 100 ms + 一批处理的耗时
- 历史：`8e7d3a83` 引入 response/notice 消费线程；`f572e8cc` 改成
  “收完队列才等待”的 `AkWaitResponse` 模型。无期限 join 从引入起就是如此。
- 归属：**A。** 补 `close_join_signal` 阶段即可；预算可设 1 s，超过只记录
  signal 线程最后处理的 opcode / 队列深度。

### [BR-04] close 关提交通道并 join commit 线程

- 位置：`windows/BackendRust/src/runtime/lifecycle.rs` `close_inner`；
  `windows/BackendRust/src/runtime/dispatch.rs` `run_commit_loop` /
  `enqueue_commit`
- 等待形态：mpsc `Receiver::recv()`（commit 线程）+ `JoinHandle::join()`
  （close 线程）
- 下游：close；第二个 close（经 BR-01）
- 上游：close 取走 `commit_sender` 后通道关闭，commit 线程把队列里剩余
  `CommitJob` 做完再退出；每个 job 走 `commit_disk_runtime_staging`
- 上游是否干净：**否（条件性）。** 单看通道：sender drop 后 `recv()` 必然
  返回 `Err`，队列有界于响应到达数，退出条件干净。但每个 job 会
  `media.write_locked()`，网络媒体在 `DiskSession::write_at` 里可进
  `wait_for_binding` 或 `pending.recv`，无期限；commit 线程因此不退出，close
  的 join 也就不返回。`closing` 没有被 commit 路径读取，无法提前打断。
- 当前兜底：都没有；心跳超时只让 `pending.recv` 失败并转成重连等待，不会让
  `wait_for_binding` 结束。没有 probe 看到“commit 卡在 media 写 / 重连绑定”。
- 历史：`8e7d3a83` 引入单一提交线程；`dafe43b7` 把媒体拷贝移到 runtime 锁外；
  `658f40b5` 拆 adopt 两阶段；`f572e8cc` 把 release 等待改成无界。通道关闭
  语义一直是“排空后退出”，没有取消语义。
- 归属：**B（R1 的一边）。** 修上游：close 在 join 前关闭/取消 logical
  session，或让 commit 路径检查 `closing` 并放弃当前 job（记录保留在 staging，
  由后续 Discard 收口）。只给 join 加超时会把 media 交给仍在写的线程，不可行。

### [BR-05] `remove_disk_runtime` 的 `removing` 轮询

- 位置：`windows/BackendRust/src/runtime/disks.rs` `remove_disk_runtime`
- 等待形态：轮询 + `thread::sleep(1 ms)`（无期限）
- 下游：第二个拆除调用者（应用删除与 `close()` 的 `remove_all` 可能并发）
- 上游：第一个拆除者走完 `AkRemoveDisk`、`release_disk_media`、摘表，最后把
  `lifecycle.removing` 复位
- 上游是否干净：**否（条件性）。** 正常路径一定会复位；但复位发生在
  `release_disk_media` 之后，而 release 会卡在 BR-06/BR-07/BR-09。第一个
  拆除者卡住，第二个就永远在 1 ms 轮询里。
- 当前兜底：都没有；没有 stage，也没有“当前 owner 是谁”的诊断字段
- 历史：`5505f72f` 引入 `removing` 单一 owner 与置位/复位语义；`f572e8cc`
  增加 `removed` 提前返回。引入时按“控制面短睡足够”设计，没有考虑 release
  被网络或文件 I/O 卡住。
- 归属：**B（与 BR-06 同根）。** 修复放在 release 的可取消性上；轮询本身可以
  保留，但要有 `remove_wait_owner` 阶段 + 当前 owner 的 `release` 子阶段快照。

### [BR-06] `wait_for_media_instance` 等提交线程归还介质实例

- 位置：`windows/BackendRust/src/runtime/staging.rs` `wait_for_media_instance`；
  调用点 `windows/BackendRust/src/runtime/disks.rs` `release_disk_media`
- 等待形态：轮询 `media_copy_active` + `thread::sleep(50 us)`（无期限）
- 下游：remove / close 的 release；第二个拆除者（经 BR-05）
- 上游：commit 线程在 `commit_disk_runtime_staging` 末尾重新取
  `runtime.write()`、放回 `media.instance`、清 `media_copy_active`；或
  `PendingAdoption::finish` 清同一个标志
- 上游是否干净：**否（条件性）。** 代码路径上两处都会清标志（panic 除外），
  但 commit 在“标志为 true”的窗口内做 `media.write_locked()`，网络媒体可以
  无限等待。也就是说“上游会清”依赖一次可能不返回的外部 I/O。文档明确说
  数据面不做超时、回收依赖关闭会话，而关闭会话在 media Drop，Drop 又要先
  拿到实例——次序被写反了。
- 当前兜底：都没有。历史上曾有 `MEDIA_LEASE_WAIT = 2 s` 上限，`f572e8cc`
  为了“不把仍在拷贝的介质误报成已消失”删掉了上限。`BackendRust-SDK文档.md`
  §7.1 现在明写“无限等待”，但没有写“关闭会话是唯一出口”。
- 历史：`dafe43b7` 引入（2 s 上限）；`f572e8cc` 改为无界，理由见
  `docs/progress/2026-12-05.md` §2。此前第四轮审计已确认 `release_disk_media`
  是唯一拆除入口，但没有处理“commit 可能不返回”。
- 归属：**B（R1/R2 的核心）。** 修上游而不是加超时：拆除方在等待前必须有一个
  “取消数据面”的动作（关闭 logical session，或让 session 进入失败所有在途
  请求的 quiesce 状态），并保证该动作不依赖 media 实例。修完后这条等待仍是
  D 语义（收不干净不返回），但上游干净。

### [BR-07] `wait_for_direct_write_targets` 等直写目标归还

- 位置：`windows/BackendRust/src/runtime/staging.rs`
  `wait_for_direct_write_targets`；调用点 `disks.rs` `release_disk_media`
- 等待形态：原子计数 `direct_writes` 排空 + `thread::sleep(50 us)`（无期限）
- 下游：remove / close 的 release、media adopt / drop
- 上游：AppKernel 写 worker 在退出前调用 `release_write_targets`（MustRun
  回调）；`AkRemoveDisk` 成功返回意味着 worker 已 join
- 上游是否干净：**是，按驱动契约。** `docs/protocols/driver-app/close-invariants.md`
  I1/I2 与 `worker.c` 的停机顺序保证：worker 退出前归还直写租约；成功路径上
  `direct_writes` 应已为 0。这条等待是防御性的，不是正常路径的主要阻塞。
  若计数不归零，说明 AppKernel worker / release 回调违反了 I2，属于驱动 bug。
- 当前兜底：无超时；`release_disk_media` 只在计数非 0 时调用等待
- 历史：`6f139f17` 引入（2 s 预算，超时记日志后继续）；`f572e8cc` 改为无界，
  与 `wait_for_media_instance` 同一次决策。第四轮审计曾论证成功路径上
  `direct_writes == 0`（见 `docs/progress/2026-12-03/第四轮审计.md` P1-1），
  所以这里的无界是“信任驱动契约”。
- 归属：**D（no-return）。** 写契约：`direct_writes` 不归零就不返回；不变量
  被破坏表现为硬挂，而不是提前释放 media。补一个 debug 阈值（例如 2 s）和
  `release_wait_direct_writes` 阶段即可。

### [BR-08] 系统弹出接管第一阶段的 2 秒所有权转移

- 位置：`windows/BackendRust/src/runtime/disks.rs` `take_managed_disk_staging`；
  常量 `STOP_ADOPT_TIMEOUT`
- 等待形态：`try_write` 轮询 + `media_readers == 0` + `media.instance.take()`
  + `thread::sleep(50 us)`，带绝对 deadline
- 下游：事件线程 `settle_stop_pending` / `adopt_managed_disk_staging`
- 上游：commit 线程归还实例、读租约归零；或 deadline 到点
- 上游是否干净：**是（有限截止）。** 到点返回 `None`，`settle_stop_pending`
  回非零 status 的 ack，驱动按弹出失败保留 target；不会把“还在拷贝”误报成
  “已接管”。2 s 与驱动 3 s ack 预算的差值留给事件轮询和传输。
- 当前兜底：`STOP_ADOPT_TIMEOUT = 2 s`；常量断言小于 `STOP_ACK_TIMEOUT = 3 s`；
  没有 probe 看到“接管第一阶段在等 media 实例 / 读租约”
- 历史：`658f40b5` 把接管拆成两阶段并加 deadline；`ae0281c6` 固定
  `STOP_ADOPT_TIMEOUT`；`f572e8cc` 改为“先 ack、后写回”。`0c123d24` 之前
  的旧实现会把写回放在 runtime 写锁内，属于已修问题。
- 归属：**A。** 补 `adopt_take_ownership` 阶段（deadline 剩余、media_readers、
  是否 `WouldBlock`）即可。

### [BR-09] 接管第二阶段的写回与 `media_copy_active` 释放

- 位置：`windows/BackendRust/src/runtime/disks.rs` `PendingAdoption::finish`；
  `settle_stop_pending_with`
- 等待形态：锁外阻塞写回（`Media::adopt_pending`）后重新取 `runtime.write()`；
  期间 `media_copy_active = true`
- 下游：事件线程；所有等 `media_copy_active` 的 remove / close（BR-06）
- 上游：`media.adopt_pending` 返回
- 上游是否干净：**条件性。** `NetworkMedia::adopt_pending` 只入队，立即返回；
  `DenseMemoryMedia` / `RawFileMedia` 默认路径逐个 `write_locked`，
  `RawFileMedia` 还在末尾 `FlushViewOfFile` + `sync_all`，是无期限文件 I/O。
  写回不返回，`media_copy_active` 就不清，拆除只能等。ack 已经发出，失败也不能
  改判，所以这条等待只能以“介质写回最终返回”为出口。
- 当前兜底：没有超时；ack 前有 `STOP_ADOPT_TIMEOUT`，ack 后的写回不受它约束
  （设计如此）
- 历史：`658f40b5` 拆两阶段；`f572e8cc` 保证 report 在 writeback 之前。
  第四轮审计只讨论“不持锁写回”，没有讨论写回期间 `media_copy_active`
  对 release 的影响。
- 归属：**B（本地所有权边界缺陷）。** 让 `finish` 先清 `media_copy_active`
  并把 media 放回 runtime（或把所有权完全交给 media 的独立 worker），再做
  可能阻塞的写回；或者让 `adopt_pending` 只做所有权转移，写回由 media 自己
  的 worker 异步完成。否则 release 的等待被一个与拆除无关的介质写回拖住。

### [BR-10] staging backlog 的 Condvar 背压

- 位置：`windows/BackendRust/src/runtime/staging.rs` `wait_for_staging_space`；
  `runtime/model.rs` `StagingBacklog`；`runtime/callbacks.rs` `host_stage_write`
- 等待形态：`Mutex` + `Condvar::wait_timeout`，每次最多 100 ms，总上限 3 s
- 下游：AppKernel 写 worker（`stage_write` 回调）
- 上游：commit 完成或拒绝时 `release_backlog_locked` 递减并 `notify_one`；
  `closing` 置位时等待提前结束
- 上游是否干净：**否（条件性）。** 正常 commit 会释放片段；但 commit 租约
  超时（BR-12）只把记录放回 staging、不重试，backlog 会一直停在 limit。
  3 s 到点后 `wait_for_staging_space` 直接 `break`，`host_stage_write` 仍然
  接受这笔写，内存上限被静默突破。也就是说等待本身有界，但它用“放弃背压”
  来结束，而不是“上游推进条件”。
- 当前兜底：`STAGING_BACKLOG_WAIT = 3 s`；无 probe；无“backlog 超限”incident
- 历史：`ddd68f30` 引入（此前 staging 曾涨到约 10k 个 1 MiB buffer、进程
  12.8 GB，见 `docs/progress/2026-10-17.md`）；`0c123d24` 拆模块后逻辑不变。
  引入时明确写了“commit 一直失败也不能把 worker 困住”，所以 3 s 后放行是
  有意的取舍，但没有补失败后的隔离。
- 归属：**B。** 修上游失败路径：commit 失败后要重试 / 把盘置故障 / 拒绝新写，
  而不是让 backlog 永久 pinned 后靠 3 s 放行。A 侧的 probe 要能看到
  `pending >= limit` 和“等待因超时放行”的次数。

### [BR-11] 读写回调等 `media_copy_active` 结束

- 位置：`windows/BackendRust/src/runtime/staging.rs`
  `read_lock_when_media_is_ready`；调用点 `runtime/callbacks.rs`
  `host_read_bytes` / `host_read_source` / `host_write_target`
- 等待形态：`RwLock::read` + 64 次 `yield_now`，之后 `sleep(50 us)`（无期限）
- 下游：AppKernel 读/写 worker 回调
- 上游：commit 或 `PendingAdoption::finish` 清 `media_copy_active`
- 上游是否干净：**是（自身），但共享 BR-06 的风险。** 所有控制流路径都会在
  拷贝结束后清标志；拿不到标志只可能是脏窗口之外的 bug。问题是 commit 在
  窗口内可能无限等网络，读/写回调因此无限等；这会把 AppKernel worker 拖进
  R1/R2。
- 当前兜底：没有超时；没有 probe 区分“等 commit 拷贝”和“等 adopt 写回”
- 历史：`dafe43b7` 引入；`6f139f17` 在 `host_read_bytes` 上增加读租约；
  `f572e8cc` 保留。此前第二轮审计（`docs/progress/2026-12-03/第二轮审计.md`
  #5）修的是“不要持 runtime 锁跨网络读”，没有修“等窗口的循环无界”。
- 归属：**A。** 补 `read_wait_media_copy` 阶段（自旋次数、等待时长、
  `media_copy_active` 的来源是 commit 还是 adopt）。它的收敛依赖 BR-06。

### [BR-12] commit 等读租约归零（`MEDIA_LEASE_WAIT`）

- 位置：`windows/BackendRust/src/runtime/staging.rs`
  `commit_disk_runtime_staging`
- 等待形态：`try_write` 轮询 + `media_readers` 原子排空；前 200 us 自旋，
  之后 `sleep(50 us)`，总 deadline 2 s
- 下游：commit 线程（唯一的媒体写者）
- 上游：读租约持有者调用 `release_read_sources`；AppKernel 在 ack 批提交完成
  后走 MustRun 回调归还，正常情况下有限
- 上游是否干净：**条件性。** 正常归还路径干净；但 endpoint 停止结算时 2 s
  到点，commit 返回 `false`，记录仍在 staging，**没有重试**。信号线程只记一行
  “commit write failed”，之后不会再有同一 event 的提交。backlog 不释放，
  读 overlay 还能看到这笔写，但媒体永远没有它；直到拆除时被 Adopt。
- 当前兜底：`MEDIA_LEASE_WAIT = 2 s`
- 历史：`1687cbe0` 引入读直通租约与 2 s 预算；`dafe43b7` 把拷贝移到锁外并
  保留同一预算；`6f139f17` 把租约计数改成 SeqCst 双计数握手。失败不重试从
  引入起就存在。
- 归属：**B。** 修法：超时后 requeue 同一个 `CommitJob`（带退避和次数上限），
  或把盘置为故障并让上层拒绝/丢弃；不能留下“已 final 但未落媒体”的记录还
  继续接受同区间的新写。

### [BR-13] 读回调获取媒体读租约（`MEDIA_LEASE_WAIT`）

- 位置：`windows/BackendRust/src/runtime/staging.rs`
  `acquire_media_read_lease`；调用点 `runtime/callbacks.rs` `host_read_bytes`
- 等待形态：`read_lock_when_media_is_ready` + `media_readers` / `direct_writes`
  双计数 + 自旋/`sleep(50 us)`，deadline 2 s
- 下游：AppKernel 读 worker
- 上游：直写目标归还（`release_write_targets`）或 commit 窗口关闭
- 上游是否干净：**是（有限预算）。** 到点返回 `None`，`host_read_bytes` 回
  `AK_STATUS_UNSUCCESSFUL`，由上层按这次 SRB 失败处理；不会读到正在被直写的
  内存。
- 当前兜底：`MEDIA_LEASE_WAIT = 2 s`
- 历史：`6f139f17` 引入，解决第三轮审计“直写与读拷贝并发”的问题
  （`docs/progress/2026-12-03/第三轮审计.md`）。
- 归属：**A。** 补 `read_wait_lease` 阶段（等待原因：直写计数还是 commit
  窗口）即可。

### [BR-14] 回调与短临界区的锁图（runtime / slot_buffers / backlog / session / map）

- 位置：`windows/BackendRust/src/runtime/callbacks.rs`、`staging.rs`、
  `disks.rs`、`dispatch.rs`、`lifecycle.rs`
- 等待形态：`RwLock` / `Mutex` 获取；临界区内只做表操作、拷贝句柄、短内存
  操作或 map 查询
- 下游：所有回调线程、提交线程、信号线程、控制线程、诊断线程
- 上游：持锁者自身不跨外部 I/O（例外见 BR-15/16/17）；锁顺序见附录 A
- 上游是否干净：**是。** 关键顺序是 `runtime -> slot_buffers`、
  `runtime -> backlog.pending`；`wait_for_staging_space` 先放 runtime 读锁
  再取 backlog，不构成反向嵌套。`PendingAdoption::finish` 是唯一的
  `runtime.write -> disk_runtimes` 嵌套，另一侧没有 `disk_runtimes` 持有者
  去取 runtime 锁，不形成环。`session` 锁在 `try_create` 里是
  `create_gate -> session`，`open` 是 `session -> close_gate.phase`，close
  owner 不持 phase 等 session，也不形成 ABBA。
- 当前兜底：无；没有锁顺序断言
- 历史：`8e7d3a83` 起逐步形成；`6f139f17` 把直写/读租约统一到 runtime 读锁下；
  `5505f72f` 统一拆除 owner；`f572e8cc` 把 adopt 的两阶段固定下来。
- 归属：**A。** 不建议给这些短锁加超时；建议在 debug 构建加锁顺序断言，
  并把“当前线程持有哪些 runtime 锁”纳入阶段快照的辅助字段（可选）。

### [BR-15] 盘状态快照持 `runtime.read()` 跨 `AkQueryDiskState`

- 位置：`windows/BackendRust/src/runtime/disks.rs`
  `make_managed_disk_snapshot`；`snapshot_managed_disks` /
  `query_debug_snapshot`
- 等待形态：`RwLock::read` + AppKernel 查询（`AkDiskLookupPin` + 短暂
  `disk->Lock` 共享）
- 下游：宿主状态查询线程（rust-cli / tauri 的诊断或 UI 轮询）
- 上游：`AkQueryDiskState` 返回；AppKernel 侧只持有盘锁做结构体拷贝，不取
  会话生命周期门，也不发控制命令
- 上游是否干净：**是。** 这条路径的 FFI 是本地短操作；它不会因为网络或
  控制通道停住。它仍持 runtime 读锁跨 FFI，但 AppKernel 的临界区很短，不会
  把 `remove_disk_runtime` 的写锁饿死到无界。真正无界的是 BR-16 的 notify /
  report。
- 当前兜底：无；`fill_disk_runtime_counts` 与 `try_worst_disk_wait_state`
  使用 `try_read` / `try_lock`，不参与阻塞
- 历史：`8e7d3a83` 引入快照；`f572e8cc` 在 `creating` 阶段跳过 FFI。
  `docs/tmp/2026-12-06-akdisk-handle-refactor.md` 的 Q7 / B1 讨论的是
  query-after-free，不是等待收敛。
- 归属：**A。** 可保留；补 `snapshot_query` 阶段只用于确认“状态查询偶尔会
  排在一次拆除后面”。

### [BR-16] notify / report 持 `runtime.read()` 跨无界控制 FFI

- 位置：`windows/BackendRust/src/runtime/disks.rs`
  `notify_managed_disk_data_changed_with`、
  `report_managed_disk_staging_adopted`
- 等待形态：`RwLock::read` + `AkQueryDiskState` / `AkNotifyDiskDataChanged` /
  `AkReportStagingAdopted`
- 下游：控制线程（notify 的宿主调用方）；stop-pending 的事件线程（report）
- 上游：AppKernel 返回控制命令。`AkDiskNotifyDataChanged` /
  `AkDiskReportStagingAdopted` 故意不取会话 LifecycleLock（避免 close 等
  worker、worker 等门的死锁），但它们会
  `AkSessionAcquireTransport` + `AkProtocolSendMessage`，后者用
  `GetOverlappedResult(..., TRUE)` 无限等控制 IOCTL
- 上游是否干净：**否。** 生命周期锁的问题被绕开了，但“控制命令可能不返回”
  没有解决。持 runtime 读锁跨这条命令时，`remove_disk_runtime` 需要的
  `runtime.write()` 永远拿不到；`close()` 的 `remove_all` 同样。report 还在
  `media_copy_active = true` 的窗口内（BR-09 / R5），report 不返回，
  release 也等不到实例。
- 当前兜底：都没有；没有阶段区分“notify 在等控制命令”和“report 在等控制
  命令”
- 历史：notify 由 `3d15a74e` 起；report 由 `448bd86e`（系统弹出接管）引入；
  两者都在 `8e7d3a83` / `0c123d24` 的 runtime 形状里持读锁调 FFI。第四轮/
  第五轮审计（Q15/Q16、R5-BR-P0-1）讨论的是句柄 UAF 与 TIMEOUT 语义，没有把
  “FFI 无界 + 持 runtime 读锁”单独列成等待缺陷。
- 归属：**B。** 修法：在锁内只取 handle / pin（新句柄表下就是 lookup），
  放锁后调 FFI，返回后再按 Arc 身份 / 句柄代次复核；或者把控制命令改成有
  预算的可取消调用。绝不能持 `runtime.read()` 跨 `AkProtocolSendMessage`。

### [BR-17] `open()` 持 `session` Mutex 跨 `AkOpen`，close 末端等同一把锁

- 位置：`windows/BackendRust/src/runtime/lifecycle.rs` `BackendContext::open` /
  `close_inner`；`windows/BackendRust/src/runtime/disks.rs`
  `remove_managed_disk_with` / `remove_all_managed_disks_internal`；
  `windows/BackendRust/src/runtime/diagnostics.rs`
  `BackendDiagnosticHandle::try_snapshot`
- 等待形态：`Mutex` 获取（`session`），持锁跨 AppKernel 打开/查询
- 下游：并发 open、remove、close、诊断快照
- 上游：`AkOpen` 返回。`AkSessionOpen` 会打开控制设备并调用
  `AkProtocolQueryKmdfInfo` / `AkProtocolQueryScsiInfo`（同样是
  `AkProtocolSendMessage` 的无限等待）
- 上游是否干净：**否。** `open()` 从入口到返回一直持有 `session_guard`，
  中间跨 `AkOpen`、线程创建和 session 查询；`remove_managed_disk_with` 和
  `remove_all` 第一步都要拿 `session` 锁。控制设备/驱动卡住时，open 不返回，
  remove/close 在这把 Mutex 上无界等待。诊断的 `try_snapshot` 也用
  `session.try_lock()`，它拿到后跨 `AkQuerySessionState/Stats`，会挡住 close
  的最后一步（但 try 失败时不影响别人）。
- 当前兜底：都没有；`open_status` / `open_succeeded` 只用于失败文本，不是
  等待预算
- 历史：`8e7d3a83` 的 open 形状；`5505f72f` 给 close 加了 `create_gate` /
  phase 串行；`f572e8cc` 修了 `open()` 在 close 期间写回 phase 的问题
  （R5-BR-P1-1），但没有缩小 session 锁的临界区。
- 归属：**B。** 修法：`open()` 只在锁内交换 session 数值/状态，把 `AkOpen`
  放到锁外，成功后用一次短锁安装；或者引入 session 代次 + 安装时的 CAS。
  remove/close 不应在控制调用期间被一把 Rust `Mutex` 挡住。

### [BR-18] 进程退出路径不 join commit、不 `AkClose`

- 位置：`windows/BackendRust/src/runtime/lifecycle.rs`
  `shutdown_for_process_exit`；`runtime/mod.rs` `Drop for BackendContext`
- 等待形态：只 join signal 线程；不 join commit 线程；不调用 `AkClose`；
  有意 `mem::forget` `Inner`
- 下游：进程退出（`Drop`）
- 上游：不适用；这是显式放弃收束
- 上游是否干净：**不适用 / D。** 进程退出时网络通常已不可用，等待 commit
  或 `AkClose` 会把退出挂死。当前选择是：停信号线程、丢 sender、把 commit
  线程和仍被 worker 引用的 media 交给进程回收。`AkClose` 不调用，也不析构
  仍可能被 AppKernel worker 使用的 media。
- 当前兜底：有意泄漏；没有日志之外的可观察状态（只 append 一行
  “process exit path: close skipped”）
- 历史：`5505f72f` 把 `BackendContext::Drop` 从受控 close 改成进程退出路径；
  `f572e8cc` 保留。此前第四轮审计指出 `Drop` 与 watcher 并发会与 adopt
  重叠，改成“不 close、只放弃”后这条路径不再有等待。
- 归属：**D。** 契约要写清：进程退出路径不保证盘 worker 已退出、media 已
  释放、session 已关闭；它只保证不再接受新写、不再把未提交数据写回。任何
  需要“干净退出”的调用必须显式走 `close()`。

### [BR-19] 拆除路径没有显式等 `media_readers` 归零

- 位置：`windows/BackendRust/src/runtime/disks.rs` `release_disk_media`；
  `windows/BackendRust/src/runtime/staging.rs` `MediaReadLease`
- 等待形态：读租约计数排空（`media_readers`），但拆除路径**不等待**它
- 下游：media adopt / drop
- 上游：`AkRemoveDisk` 成功意味着 AppKernel 读 worker 已 join、已提交读批
  的 source lease 在批完成/取消时归还（`AkDiskReleaseReadSourceLeases`）
- 上游是否干净：**是，按驱动契约。** `host_read_source` 的租约在 ack 批
  提交后由 `release_read_sources` 归还；`AkRemoveDisk` 的 worker join 保证
  没有新的回调。但 BackendRust 自己不检查这个计数，完全依赖 AppKernel 的
  join 语义。
- 当前兜底：无计数检查；只有 commit 路径会等 `media_readers == 0`
- 历史：`1687cbe0` 引入读租约；`6f139f17` 在 `host_read_bytes` 上也加租约；
  拆除路径从引入起就没有等待 `media_readers`。第三轮/第四轮审计关注的是
  “读与直写并发”，不是拆除时的租约排空。
- 归属：**D。** 契约：`AkRemoveDisk` 返回后 `media_readers` 必须为 0；
  BackendRust 不为此另设等待。若未来允许不 join worker 的拆除，必须改成
  显式等待，否则 media drop 会与驱动拷贝并发。

### 3.2 host-media（`windows/host-media/src/**`）

### [HM-01] `drain_for_release` 在 deadline 之前调用无界 `ensure_usable`

- 位置：`windows/host-media/src/network/media.rs` `NetworkMediaInner::drain_for_release`
- 等待形态：`DiskSession::ensure_usable()` -> Auto 会话的
  `ReconnectSession::wait_for_binding`（`Condvar::wait`，无期限）
- 下游：`NetworkMedia::drop`（由 BackendRust `remove` / `close`、tauri
  拔出/删除、rust-cli reaper 触发）
- 上游：Auto 会话的重连协调器恢复 binding；或会话被关闭/进入 terminal
- 上游是否干净：**否（条件性）。** `drain_for_release` 先算
  `session.is_connection_alive() && session.ensure_usable().is_ok()`，**之后**
  才 `let deadline = Instant::now() + timeout`。`ensure_usable` 在会话暂时
  无 binding 时会进无期限 `wait_for_binding`，5 秒排空预算根本没有覆盖这一步。
  `is_connection_alive()` 为 false 时会短路，所以触发窗口是“物理连接在、
  会话 binding 在恢复/短暂失效”或“对端停答但 TCP 未断”。
- 当前兜底：外层 `CACHE_QUIESCE_TIMEOUT = 5 s` 只约束后面的
  `sync_gate.lock_until`、cache flush 和 adopted 轮询；不约束
  `ensure_usable`。没有 probe
- 历史：`e4cff15e` / `7200051d` 引入 `drain_for_release` 时就是先判
  usability 再算 deadline；`f572e8cc` 把“会话不可用也算排空”的 fallback
  删除，改成 Adopt 必须真正排空，但没有把这次判定改成带 deadline。
  `docs/tmp/2026-12-04-close-pause-lifecycle.md` §数据处置只写了“会话不可用时
  返回未排空”，默认 `ensure_usable` 会立即返回。
- 归属：**B。** 修法：先算 deadline，再
  `session.ensure_currently_usable(remaining)` 或 `try_ensure_usable`；
  “当前不可用”直接按未排空返回 false，由 inner Drop 关闭会话唤醒 worker。
  这同时消掉 R1/R4 里“Drop 在会话门前先卡住”的一段。

### [HM-02] `drain_for_release` 的 SyncGate / cache flush / adopted 轮询

- 位置：`windows/host-media/src/network/media.rs` `drain_for_release`；
  `windows/host-media/src/network/adopted.rs` `SyncGate::lock_until`
- 等待形态：`Mutex` + `Condvar::wait_timeout(deadline)`；`cache.flush_and_wait`
  带剩余预算；adopted `pending()` 10 ms 轮询 + deadline
- 下游：`NetworkMedia::drop`
- 上游：adopted worker 释放 SyncGate、cache 到达 quiescent、adopted 队列清零；
  或 deadline
- 上游是否干净：**是（有限截止）。** `lock_until` 用绝对 deadline；
  `flush_cache_for_sync(remaining)` 把剩余预算传给 cache；
  `while adopted.pending() > 0` 每 10 ms 检查 deadline。到点把
  `release_drained` 置 false，inner Drop 关闭会话唤醒 worker。
- 当前兜底：`CACHE_QUIESCE_TIMEOUT = 5 s`（`cache/src/config.rs`）；
  没有 probe 看到 Drain 的四个子阶段
- 历史：`7200051d` 先等 adopted 再 flush cache；`f572e8cc` 改成
  “先 cache flush、再 staging 直写”，并加 `SyncGate` 和 `lock_until`；
  `docs/progress/2026-12-05.md` §3 记录了这次顺序调整。
- 归属：**A。** 补 `drain_session_gate` / `drain_sync_gate` /
  `drain_cache_flush` / `drain_adopted` 阶段和 `adopted_pending` 数值即可。

### [HM-03] adopted worker 获取 SyncGate（无期限）

- 位置：`windows/host-media/src/network/adopted.rs` `run_adopted_worker`
- 等待形态：`SyncGate::lock()`（`Mutex` + `Condvar::wait`，无期限）
- 下游：adopted worker（每盘一个）
- 上游：`drain_for_release` 持门者完成 cache flush 后 `SyncGateGuard::drop`
- 上游是否干净：**是。** 持门者只有两个：adopted worker（单线程，不会与
  自己并发）和 `drain_for_release`；drain 的 flush 受 deadline 约束，
  `Drop` 一定会释放门。worker 不会永久排在门上，除非 drain 自己卡在
  HM-01（那一步发生在拿门之前）。
- 当前兜底：无；没有 `sync_gate_held` 诊断
- 历史：`f572e8cc` 引入；之前 worker 直接 `write_locked`，没有顺序门。
- 归属：**A。** 补 `sync_gate_held` / `adopted_wait_gate` 阶段。

### [HM-04] adopted worker 的 cache flush

- 位置：`windows/host-media/src/network/adopted.rs` `run_adopted_worker`；
  `media.rs` `flush_cache_for_sync`
- 等待形态：`cache.flush_and_wait(CACHE_QUIESCE_TIMEOUT)`（`Mutex` +
  `Condvar::wait_timeout`，5 s 上限）
- 下游：adopted worker（持有 SyncGate）
- 上游：cache scheduler/flush worker 把脏块写到远端并到达 quiescent，或超时
- 上游是否干净：**条件性。** `flush_and_wait` 自带 deadline；失败的 flush
  会让 worker 把记录放回队首并 `sleep(500 ms)` 重试。flush worker 自己可能
  在 `DiskSessionAtIo::write_at` 里等远端或会话，但这只影响 flush 进度，不会
  让 `flush_and_wait` 超过 5 s。
- 当前兜底：5 s；worker 的 500 ms 重试没有上限（见 HM-06）
- 历史：`f572e8cc` 把“先 flush cache 再直写 staging”固定进 worker。
- 归属：**A。** 补 `adopted_flush_cache` 阶段。

### [HM-05] adopted worker 的直写（无期限网络等待 + 持强引用）

- 位置：`windows/host-media/src/network/adopted.rs` `run_adopted_worker`
- 等待形态：`write_adopted_direct` -> `DiskSession::write_at` ->
  `ensure_usable` / `wait_for_binding` / `pending.recv`（无期限）
- 下游：adopted worker；media drop 的排空；BackendRust 的 remove/close
- 上游：会话恢复或 `session.close()`
- 上游是否干净：**否。** 两个独立缺陷叠加：
  1. worker 在调用前 `Weak::upgrade()` 出强 `Arc<NetworkMediaInner>`，并在
     整个 `sync_gate.lock()` + `flush_cache_for_sync` + `write_adopted_direct`
     期间持有。能调用 `session.close()` 的 `NetworkMediaInner::drop` 需要强引用
     归零；worker 等网络时强引用不归零。
  2. worker 失败后把记录 `push_front` 并 `sleep(500 ms)`，`stop` 只在队列空
     时检查；所以即使 Drop 已经把 `AdoptedQueue::stop` 置位，队列非空时 worker
     仍会继续重试。Adopt 的记录会在旧会话恢复后继续写远端，Discard 之外没有
     取消。
- 当前兜底：没有超时；没有“worker 卡在哪个 offset / 哪个 session 状态”的
  诊断。`MediaDiagnostics` 不暴露 adopted worker 状态
- 历史：`e4cff15e` / `7200051d` 引入 adopted worker；`448bd86e` 系统弹出接管
  接入；`f572e8cc` 增加 SyncGate 与 discard 检查。worker 持强引用从引入起
  就是如此；第五轮审计 R5-RH-P1-1 只讨论了“会话不可用也算排空”。
- 归属：**B（R3 的核心）。** 修法：worker 不要在阻塞调用期间持有强
  `Arc<NetworkMediaInner>`——只 clone 出需要的 `DiskSession`/路径引用和
  `discard` 标志，或让 Drop 有一个独立于强引用的 `cancel` 句柄（AtomicBool +
  session clone）先关闭会话；同时每轮循环先检查 `stop`，不要只在队列空时
  检查。

### [HM-06] adopted 队列的 Condvar 与重试 sleep

- 位置：`windows/host-media/src/network/adopted.rs` `run_adopted_worker` /
  `AdoptedQueue`
- 等待形态：`Condvar::wait_timeout(500 ms)`；失败后 `sleep(500 ms)` 重试
- 下游：adopted worker；`pending()` 计数
- 上游：enqueue `notify_all`；或 500 ms 周期醒来
- 上游是否干净：**是（有界）。** 即使没有新记录，worker 每 500 ms 也会醒来；
  失败重试同样 500 ms。真正的无界在 HM-05 的写调用，不在这个等待。
- 当前兜底：500 ms 轮询；没有 `adopted_pending` / 最后错误诊断
- 历史：`e4cff15e` 起；`f572e8cc` 增加 discard 检查和 SyncGate。
- 归属：**A。** 补 `adopted_pending`、`adopted_last_error_kind`、
  `adopted_retry_count`。

### [HM-07] `NetworkMediaInner::drop` 的关闭会话判定与 `drop(cache)` join

- 位置：`windows/host-media/src/network/media.rs` `Drop for NetworkMediaInner`；
  跨到 `cache/src/cache/lifecycle.rs` `Drop for Cache`
- 等待形态：`session.close()`（可能 1 s 控制 flush）+ `Cache::drop` 的
  `join(worker)`（无期限）
- 下游：media drop 的调用者（tauri 命令线程 / rust-cli reaper / BackendRust
  拆除线程）
- 上游：cache worker 停止；`Cache::drop` 先 `request_stop` + `notify_all`，
  再 join
- 上游是否干净：**条件性。**
  - Adopt 且未排空：会先 `session.close()`，cache worker 的
    `DiskSession` 调用会失败返回，join 有限。
  - Discard：`drain_for_release` 直接返回 true，inner Drop 在
    `discard_pending && is_connection_alive()` 时**不关闭会话**（为了保留
    Auto 会话可重挂），随后 `drop(cache)` join。若 flush worker 卡在
    `pending.recv`（TCP 在、对端停答），join 无期限（R4）。
  - Adopt 已排空：`is_quiescent` 保证 flush 空闲，join 正常；但
    `is_quiescent` 只看 resident/flush，不覆盖旁路读等其他在途 AtIo。
- 当前兜底：无；`release_drained` 只决定是否 close，不是 join 的预算
- 历史：`7200051d` 引入“外层排空、内层按结果关闭会话”；`f572e8cc` 保留。
  第五轮审计 R5-RH-P1-1 只修了“不可用也算排空”的 fallback。
- 归属：**B（R4 的核心）。** 修法：`Cache::drop` 的 join 要么有 deadline
  （超时泄漏 worker 并记 incident），要么在 Drop 前无条件让 cache worker
  可取消（关闭会话或给 AtIo 一个 cancel token）。`Discard` 不能既保留会话
  又保证 Drop 有界，必须二选一。

### [HM-08] `NetworkMedia::read_locked` / `write_locked` 调网络数据面

- 位置：`windows/host-media/src/network/media.rs` `read_locked` /
  `write_locked` -> `cache_io.rs` `DiskSessionAtIo`
- 等待形态：`DiskSession::read_at` / `write_at` -> `ensure_usable` /
  `wait_for_binding` / `pending.recv`（无期限）；cache 前台还可能等
  `wait_for_flush_submission`（cache 内 Condvar）
- 下游：BackendRust commit 线程、AppKernel 读/写 worker、cache worker
- 上游：网络 binding 恢复 / 对端响应 / 会话关闭
- 上游是否干净：**否（外部依赖）。** 这是 C 类：数据面按
  `docs/projects/rust-cli/network.md#数据面超时边界` 明确不做单笔 I/O 超时，
  活性由心跳证明，回收依赖关闭会话。此层不能自己加超时；需要的是让上层
  在拆除/退出时先关闭会话（R1/R2/R4 的修法）。
- 当前兜底：心跳 5 s / `CONN_HEARTBEAT_TIMEOUT = 5 s` 只覆盖传输失效；
  `pending.recv` 的对端停答没有本地出口；`DiskSessionDiagnosticSnapshot`
  暴露 `reconnect_blocked_io`，但没有单笔请求年龄
- 历史：`1687cbe0` / `e4cff15e` 起；`f572e8cc` 把 adopted 写从 `write_locked`
  改成 `write_adopted_direct`（绕过 cache），但 `read_locked` / `write_locked`
  仍走数据面。
- 归属：**C。** 不在此层加超时；记录“拆除前必须关闭会话”的契约，并把
  `blocked_io`、最老 pending 请求年龄接入 YDDR（gateway 快照已有
  `oldest_request_age_micros`）。

### [HM-09] `RawFileMedia` 的 file Mutex / mapping RwLock 跨文件 I/O

- 位置：`windows/host-media/src/raw_file_media.rs` `read_locked` /
  `write_locked` / `flush`
- 等待形态：`Mutex<File>` / `RwLock<()>` 获取，持锁跨
  `seek_read` / `seek_write` / `FlushViewOfFile` / `sync_all`
- 下游：BackendRust commit 线程、读 worker、adopt 写回、Drop
- 上游：操作系统文件 I/O 返回
- 上游是否干净：**外部依赖。** 本机正常磁盘会返回；网络文件系统、坏卷、
  过滤器驱动卡住时不返回。锁本身只把这些 I/O 串行化，不会制造额外的环。
- 当前兜底：无超时；`Drop` 里 `flush()` 吞掉错误
- 历史：`e4cff15e` 合并到 host-media；`658f40b5` 让 `adopt_pending` 传播
  flush 错误；第四轮审计讨论过 `DenseMemoryMedia` 写锁，不是这里的等待。
- 归属：**C。** 记录：本机文件 I/O 不做超时；如果产品要求坏卷可退出，需要
  在宿主层引入可取消 I/O 或把盘置故障，不在 media 锁上加超时。

### [HM-10] `RawFileMedia::adopt_pending` 在调用线程同步写回 + flush

- 位置：`windows/host-media/src/raw_file_media.rs` `adopt_pending`；
  调用方 `BackendRust/src/runtime/disks.rs` `PendingAdoption::finish` /
  `adopt_managed_disk_staging`
- 等待形态：逐个 `write_locked` + `flush`（`FlushViewOfFile` + `sync_all`），
  无期限；运行在事件线程或宿主调用线程
- 下游：系统弹出事件线程（ack 已发出后）、TargetRemoved 清理线程、
  应用侧 remove 的 adopt 路径
- 上游：文件系统写回完成
- 上游是否干净：**不适用 / D + C。** 设计上 ack 之后才写回，失败只能记日志；
  TargetRemoved 路径是同步接管，失败把记录放回 staging。数据量上限来自
  staging backlog（最多约 256 个片段，单片段最大 write-slot），一次弹出可能
  同步写几百 MiB 并 fsync。
- 当前兜底：无超时；没有进度/大小诊断
- 历史：`658f40b5` 让 flush 错误向上传播；`f572e8cc` 把写回固定在 ack 之后；
  `448bd86e` 引入系统弹出接管。
- 归属：**D（no-return 写回契约）+ C（文件系统）。** 契约：ack 后的写回不设
  超时、失败只记日志；TargetRemoved 的同步接管失败会把记录放回 staging。
  调用方必须知道事件线程可能被这段写回阻塞。

### [HM-11] `DenseMemoryMedia` 的 `RwLock<DenseBuffer>`

- 位置：`windows/host-media/src/dense_memory_media.rs` `read_locked` /
  `write_locked` / `source_ptr` / `target_ptr`
- 等待形态：`RwLock` 读/写获取，持锁做内存拷贝
- 下游：BackendRust commit / 读 worker
- 上游：持有者完成内存拷贝（有限、无外部 I/O）
- 上游是否干净：**是。** 临界区只有 `copy_nonoverlapping`；直写/裸指针路径
  的互斥由 AppKernel 租约负责，不在这把锁上。
- 当前兜底：无；不需要
- 历史：`658f40b5` 把写路径改成独占锁（此前用 `UnsafeCell` + 共享锁，两个
  写会别名）。
- 归属：**A。** 不需要额外预算；可选的 contention 计数即可。

### 3.3 network-core（`windows/network-core/src/**`）

### [NC-01] TCP / DNS / TLS / Hello 的 bootstrap 预算

- 位置：`windows/network-core/src/gateway_connection.rs`
  `connect_with_bootstrap_timeout`；`gateway_connection/support.rs`
  `BootstrapBudget` / `complete_tls_handshake`；`hello_client.rs`
- 等待形态：同步 TCP connect、TLS 握手循环、Hello 读/写；共享 5 s 绝对 deadline
- 下游：`NetworkRuntime::acquire_with_setup_and_phase`、重连 worker
  `connect_replacement`
- 上游：TCP 连接、TLS 握手、Hello 响应完成；或预算耗尽
- 上游是否干净：**大部分是，有一个已知缺口。**
  - TLS 握手每一步用 `deadline - elapsed` 设置 socket timeout；
  - Hello 在明文路径用 `perform_client_hello_with_timeout(remaining)`；TLS
    路径先把 socket 读/写 timeout 设为剩余预算，再走
    `perform_client_hello_over_stream`；
  - `BootstrapBudget::remaining` 在预算用尽时返回超时错误。
  - **缺口**：`TransportClient::open_stream` -> `connect_with_timeout` 对每个
    解析地址分别用 `TCP_CONNECT_TIMEOUT = 5 s`，而 `ToSocketAddrs` 本身没有
    截止时间；多地址或 DNS 停答时总耗时可以超过 5 s。`docs/progress/2026-12-05.md`
    也记录了这个未纳入共享预算的点。
- 当前兜底：5 s 共享预算（TLS/Hello）；TCP 每地址 5 s；DNS 无
- 历史：`f572e8cc` 把 TLS/Hello 合并成一个 `BOOTSTRAP_TIMEOUT = 5 s`，
  对应 `docs/protocols/network/transport.md` 的 bootstrap 段；之前 TLS 和
  Hello 各有一个预算。
- 归属：**C。** 记录：DNS 与多地址 connect 是外部依赖，必须显式给总预算或
  在文档里承认可能超过 5 s。TLS/Hello 本身是 A。

### [NC-02] heartbeat 循环的 sleep + `recv_timeout`

- 位置：`windows/network-core/src/gateway_connection/loops.rs`
  `start_heartbeat_loop`
- 等待形态：`thread::sleep(CONN_HEARTBEAT_INTERVAL = 5 s)` +
  `GatewayResponseFuture::recv_timeout(CONN_HEARTBEAT_TIMEOUT = 5 s)`
- 下游：heartbeat 线程；整条连接的断线判定
- 上游：sleep 到点 / 心跳响应到达 / 超时
- 上游是否干净：**是。** 两个等待都有上限；超时调用 `handle_disconnect`，
  关闭 transport、失败所有 pending、`outbound.close()` 唤醒队列等待者。
  heartbeat 线程不 join，连接关闭后下一轮检查 `is_connected` 退出。
- 当前兜底：5 s / 5 s；`GatewayConnectionDiagnosticSnapshot` 有
  `heartbeat_sent_age_micros` / `heartbeat_deadline_remaining_micros`
- 历史：`bc8c0de6` 起；`f572e8cc` 保留。是整栈里最干净的活性来源。
- 归属：**A。** 已有探针；不需要新预算。

### [NC-03] 数据面 `pending.recv()` 等响应

- 位置：`windows/network-core/src/disk_session/data_plane.rs`
  `read_at_once` / `write_at_once`；`gateway_connection.rs`
  `GatewayResponseFuture::recv`
- 等待形态：mpsc `Receiver::recv()`（无期限）
- 下游：AppKernel 读/写 worker（经 host-media）、adopted worker、cache worker
- 上游：receive loop `dispatch_response` 发送响应；或 `handle_disconnect` 的
  `fail_all_pending`
- 上游是否干净：**否（外部依赖）。** 传输失效时心跳会在约 5-10 s 内
  `handle_disconnect`，所有 pending 收到 `SessionUnavailable`；但“TCP 在、
  gateway 心跳正常、storer/后端不返回这笔 ReadAt/WriteAt”时没有本地出口。
  数据面按契约不做单笔超时。
- 当前兜底：心跳（只覆盖传输层）；`GatewayConnectionDiagnosticSnapshot` 的
  `oldest_request_age_micros` 能非阻塞看到最老 pending
- 历史：`bc8c0de6` 起；`fceed1ea` 把 `send_request_and_wait` 拆成
  send + `pending.recv()`，让编码段可以提前释放；`f572e8cc` 保留无期限语义。
- 归属：**C。** 不在此层加单笔 I/O 超时；记录“对端停答只能靠关闭会话/心跳
  失败收口”，并把 pending 年龄接入 YDDR。

### [NC-04] 控制请求的 5 s 等待

- 位置：`windows/network-core/src/gateway_connection.rs`
  `send_urgent_control_request_and_wait_with_timeout`；
  `GatewayResponseFuture::recv_timeout_for_control`
- 等待形态：`recv_timeout(CONTROL_REQUEST_TIMEOUT = 5 s)`
- 下游：认证、开 session、describe、pause/resume、renegotiate、
  `SessionCloseNotice` 的 close flush（后者 1 s）
- 上游：控制响应到达 / 断线 / 超时
- 上游是否干净：**是。** 超时后 `handle_disconnect(SessionUnavailable)`，
  失败所有 pending；断线时 `Disconnected` 直接返回 `SessionUnavailable`。
- 当前兜底：5 s（close notice 1 s）
- 历史：`bc8c0de6` 起；`f572e8cc` 把 bootstrap 预算统一后保留控制 5 s。
- 归属：**A。** 已有 `GatewayResponseFuture` 超时；补一个 `control_wait`
  阶段（opcode + 已等待时长）到 connection 快照即可。

### [NC-05] normal outbound 队列的 Condvar 背压

- 位置：`windows/network-core/src/gateway_connection/outbound.rs`
  `enqueue_until_with_meta`；`enqueue_data`
- 等待形态：`Mutex` + `Condvar::wait`（`deadline = None`，无期限）；
  容量 `OUTBOUND_QUEUE_CAPACITY = 64`
- 下游：数据面调用线程（持有 `IoGateGuard` 的编码段）
- 上游：io driver `try_next` 取帧；`OutboundQueues::close`；`set_session_paused`
  只影响跳过，不释放容量
- 上游是否干净：**条件性。** 正常情况下 io driver 在 socket writable 时排空；
  driver 线程退出时 `outbound.close()` 会 `notify_all`，等待者收到
  `ConnectionClosed`。socket 停写时，靠心跳 5 s 超时 -> `handle_disconnect`
  -> `outbound.close()` 给出本地出口。若 heartbeat 线程没有启动/已 panic，
  这条等待无界。
- 当前兜底：心跳间接给出约 5-10 s 出口；`TransportDiagnosticSnapshot` 有
  `normal_queue_depth` / `oldest_normal_age_micros`
- 历史：`50c7e805` / `4ea02505` 起；`f572e8cc` 让暂停 session 的 normal 队列
  满改为阻塞（之前可能断连），并删除 urgent 让步。
- 归属：**A（条件性）。** 已有队列深度快照；建议把“normal enqueue 等待”
  作为 outbound 诊断阶段，预算 5 s，并确认 heartbeat 线程的生命周期。

### [NC-06] urgent / heartbeat 队列的入队 deadline

- 位置：`windows/network-core/src/gateway_connection/outbound.rs`
  `enqueue_with_timeout` / `enqueue_until`；`gateway_connection.rs`
  `URGENT_ENQUEUE_TIMEOUT = 5 s`
- 等待形态：`Condvar::wait_timeout(remaining)`
- 下游：认证/开 session/心跳/关闭通知
- 上游：队列出现空位，或 deadline
- 上游是否干净：**是。** 到点返回 `QueueTimeout`；`send_request_with_priority`
  对 urgent 的 `SessionUnavailable` / `Transport` 错误调用 `handle_disconnect`。
- 当前兜底：5 s；队列容量 urgent 16 / heartbeat 4
- 历史：`76fb2494` 引入优先级与 urgent 预算；`f572e8cc` 保留并让 urgent
  永远优先。
- 归属：**A。** 补 urgent 入队等待阶段即可。

### [NC-07] 暂停 session 的 normal 帧被 writer 跳过

- 位置：`windows/network-core/src/gateway_connection/outbound.rs`
  `unpaused_normal_index` / `try_next`
- 等待形态：不是阻塞等待，而是“帧被无限期扣住”，直到 resume
- 下游：paused session 的 data 请求（响应会被扣住）
- 上游：`set_session_paused(session_id, false)`（resume）；`renegotiate` 在
  成功和失败路径都会 unpause
- 上游是否干净：**是。** 客户端重协商唯一入口在
  `DiskSession::renegotiate`，`resume` 与 `set_session_paused(false)` 都在
  `io_gate.resume()` 之前/同路径执行；服务端 pause 语义见
  `docs/protocols/network/client-gateway.md#SessionPause`。
- 当前兜底：队列深度诊断；没有“某 session 被扣住帧数”的 per-session 指标
- 历史：`fceed1ea` 引入 writer gate 与 pause；`f572e8cc` 删除 urgent 让步、
  改成阻塞满队列。
- 归属：**A。** 可补 per-session paused 帧计数；不是阻塞等待。

### [NC-08] `IoGate::pause` 等 active 归零

- 位置：`windows/network-core/src/disk_session/mod.rs` `IoGate::pause`
- 等待形态：`Mutex` + `Condvar::wait`（无期限）
- 下游：`DiskSession::renegotiate`（宿主切换 compact 档位）
- 上游：所有在编码段的线程 `IoGateGuard::drop` 递减 `active` 并 `notify_all`
- 上游是否干净：**条件性。** `IoGateGuard` 的 Drop 一定会 notify；数据线程
  离开编码段的条件是 `send_request` 返回。`send_request` 对 normal 帧会在
  outbound 队列满时无界等待（NC-05），所以 pause 被拖住；心跳超时会关连接、
  唤醒队列，所以本地有出口。若 heartbeat 没跑或驱动线程卡死，则无界。
- 当前兜底：心跳间接出口；没有 `io_gate_paused` / `io_gate_active` 诊断
- 历史：`9421557b` 引入 IoGate（只 paused 标志）；`fceed1ea` 增加 active
  计数与“等编码段排空”；`f572e8cc` 保留。从引入起没有 deadline。
- 归属：**A（条件性）。** 补 `io_gate_active` / `io_gate_paused` /
  `io_gate_waiters`，预算 5 s；R6 的出口依赖 heartbeat 存活。

### [NC-09] `IoGate::enter` 在暂停期间等待

- 位置：`windows/network-core/src/disk_session/mod.rs` `IoGate::enter`
- 等待形态：`Condvar::wait`（无期限）
- 下游：新的数据面读/写
- 上游：`IoGate::resume`（`renegotiate` 的正常/失败路径都会调用）
- 上游是否干净：**是，除非 `renegotiate` 线程在 pause 之后 panic。**
  `renegotiate` 用闭包执行 pause/rewrite/renegotiate/resume，`result` 为 Err
  也会 `let _ = opener.resume(...)`、`set_session_paused(false)`、
  `io_gate.resume()`。没有提前 return 跳过 resume 的路径。
- 当前兜底：无；`io_gate.paused` 可作为诊断
- 历史：同 NC-08。
- 归属：**A。** 补 paused 状态和等待者计数即可。

### [NC-10] `control_lane` 串行化握手

- 位置：`windows/network-core/src/reconnectable_session/runtime.rs`
  `GatewayRuntime::run_control`
- 等待形态：`Mutex` 获取（无期限）
- 下游：`open_session_with_setup_and_phase`、`ReconnectSession::restore_on`
- 上游：当前持有者的 auth/open/describe 序列完成；每一步有 5 s 控制预算
- 上游是否干净：**是。** 最坏约 3 个 5 s 控制请求 + describe；每个都有
  deadline。持锁者不会做无界等待（除了 `bootstrap` 的 DNS 缺口，但
  `run_control` 里是已建立连接的握手）。
- 当前兜底：控制请求 5 s；没有 lane 等待时长诊断
- 历史：`c01a9767` 引入 auto reconnect；`abbe42b1` 拆模块；
  `f572e8cc` 保留。`docs/projects/rust-cli/network.md` 要求同一 endpoint
  的控制串行。
- 归属：**A。** 补 `control_lane_wait` 阶段（owner opcode、已等待时长）即可。

### [NC-11] 控制请求超时后的断线处理

- 位置：`windows/network-core/src/gateway_connection.rs`
  `send_urgent_control_request_and_wait_with_timeout`
- 等待形态：`recv_timeout_for_control` + `handle_disconnect`
- 下游：控制调用方
- 上游：超时即由本函数调用 `handle_disconnect`，返回 `SessionUnavailable`
- 上游是否干净：**是。** 超时被转成断线，避免“控制请求悬着但连接仍被视为
  可用”。
- 当前兜底：5 s
- 历史：`f572e8cc` 之前是 5 s + 直接返回错误；本轮固定超时即断线。
- 归属：**A。** 已有 pending/queue 诊断；补 `last_control_timeout_opcode`
  即可。

### [NC-12] reconnect worker 的 `next_work` Condvar

- 位置：`windows/network-core/src/reconnectable_session/coordinator.rs`
  `run_worker` / `next_work`
- 等待形态：`Mutex` + `Condvar::wait`（无期限）
- 下游：reconnect worker（每 endpoint 一个）
- 上游：`request_reconnect` / `request_session_restore` / `connection_lost` /
  `close` / `unregister_session` 的 `wake.notify_all`；`has_open_sessions`
  为 false 或 closing 时退出
- 上游是否干净：**是，前提是 worker 没有 panic。** 所有请求路径都会在
  `runtime.state` 锁内改谓词并 `notify_all`（`request_session_restore` 特意
  在锁内 update，注释写明避免丢唤醒）。worker 退出时在同一把锁内置
  `worker_started = false`，注册方会重新拉起。若 worker 在 `restore_on` 内
  panic，`worker_started` 保持 true，没有重启入口。
- 当前兜底：`GatewayRuntime` phase / attempt count 快照；没有“worker 是否
  alive”字段
- 历史：`c01a9767` 引入；`d27ffcd6` 改 session 状态模型；`2d88ac9e` 隔离
  route-lost；`abbe42b1` 拆模块。
- 归属：**A。** 补 `worker_started` / `last_work_kind` / `last_work_started`。

### [NC-13] `wait_for_binding`（Auto 会话的数据面等待）

- 位置：`windows/network-core/src/reconnectable_session/session.rs`
  `ReconnectSession::wait_for_binding`
- 等待形态：`Mutex` + `Condvar::wait`（无期限）；`blocked_io` 计数
- 下游：所有数据面调用（`ensure_usable` / `read_at` / `write_at` /
  `renegotiate`）、host-media 的 `drain_for_release`
- 上游：当前 binding 可用；或会话 closing / terminal；否则请求 restore /
  reconnect 后继续等
- 上游是否干净：**否（外部依赖）。** 网络恢复 + coordinator 重建 binding 才
  推进；网络长期不可用时无界。设计上的唯一出口是 `DiskSession::close`
  （Auto 会话 `ReconnectSession::close` 置 closing + `notify_all`），但
  host-media 的 Drop 路径自己先卡在这条等待里（HM-01），BackendRust 的
  remove 又在 Drop 之前（R1/R2）。
- 当前兜底：无单笔 deadline；`ReconnectSnapshot.blocked_io` /
  `DiskSessionDiagnosticSnapshot.reconnect_blocked_io` 可看到等待者数量；
  `reconnect_state` / `generation` / `attempt_count` 可看到进度
- 历史：`c01a9767` 引入 auto reconnect；`d27ffcd6` 扩展 binding 状态；
  `docs/projects/rust-cli/network.md#数据面超时边界` 明确不加绑定预算。
- 归属：**C。** 保持无期限；把“拆除前关闭会话”写成硬契约（D），并让
  `blocked_io` 进入 YDDR budget probe。

### [NC-14] `wait_for_current_binding`（显式 5 s 可用性）

- 位置：`windows/network-core/src/reconnectable_session/session.rs`
  `wait_for_current_binding`
- 等待形态：`Condvar::wait_timeout`，每次最多 25 ms，绝对 deadline 由调用方
  传入（`SESSION_READY_WAIT_TIMEOUT = 5 s`）
- 下游：`NetworkRuntime::ensure_session_ready`、前台的“此刻可用”检查
- 上游：binding 可用 / 当前 attempt 失败 / deadline / closing / terminal
- 上游是否干净：**是。** 每次循环检查 deadline；25 ms 是为了在持有会话锁
  之外观察 runtime attempt 状态，避免与 `next_work` 的 ABBA（注释写明）。
- 当前兜底：5 s
- 历史：`d28da921` / `c01a9767`；`abbe42b1` 拆模块。
- 归属：**A。** 无需新预算；可补 `binding_wait_elapsed`。

### [NC-15] `GatewayRuntime` 的 `wait_for_connection` / `wait_on_current` /
`wait_before_retry`

- 位置：`windows/network-core/src/reconnectable_session/runtime.rs`
- 等待形态：`Condvar::wait_timeout`，调用方传入 timeout
- 下游：`NetworkRuntime::acquire`、reconnect worker 的退避
- 上游：连接上线/掉线、closing、timeout
- 上游是否干净：**是。** 三个函数都把 `timeout` 传给 `wait_timeout`，
  醒来后检查 closing/current；`connect_replacement` / `drop_current_connection`
  / `close` 都会 `notify_all`。
- 当前兜底：调用方 timeout（endpoint backoff 250 ms..5 s）
- 历史：`c01a9767`；`d27ffcd6` 重构；`abbe42b1` 拆模块。
- 归属：**A。** 无需新预算。

### [NC-16] endpoint acquire 的 state Mutex / changed Condvar

- 位置：`windows/network-core/src/network_runtime/opening.rs`
  `acquire_with_setup_and_phase`；`network_runtime/endpoint.rs`
  `EndpointEntry`
- 等待形态：`Mutex` 获取（`entry.state`）+ `Condvar::wait_timeout`
  （`ACQUIRE_WAIT_TIMEOUT = 5 s`）
- 下游：`open_session`、`acquire_with_setup`
- 上游：连接建立成功/失败并 `entry.changed.notify_all`；或 deadline
- 上游是否干净：**大部分是。** `EndpointState::Connecting` 和
  `Ready-but-recovering` 分支都有 deadline；但 `EndpointState::Empty` /
  非恢复的 `Ready` 替换会在**持有 `entry.state` Mutex** 的情况下执行
  `setup` + `connection.connect()`（最长受 bootstrap 5 s 约束，DNS 可能更久）。
  其他 acquirer 在这把普通 Mutex 上等待，没有 deadline，条件变量的 5 s
  对它们不生效。
- 当前兜底：5 s Condvar；Mutex 本身无
- 历史：`d27ffcd6` 重做 endpoint attempt；`abbe42b1` 拆模块；
  `f572e8cc` 保留。
- 归属：**C。** `connect` 是外部等待，DNS 本身没有预算；其他 acquirer 的
  `Mutex` 等待没有 deadline，条件变量上的 5 s 对它们不生效。建议把 connect
  移出 `entry.state` 锁（先置 `Connecting`、放锁、connect、再短锁发布），或
  至少给 state Mutex 的等待加阶段探针；在移出之前按外部依赖记录。

### [NC-17] 短状态锁（pending_requests / lifecycle / transport state / incoming_rx）

- 位置：`windows/network-core/src/gateway_connection.rs`、
  `gateway_connection/session.rs`、`transport_client.rs`
- 等待形态：`Mutex` 获取；临界区只做 map 插入/取走、状态拷贝、sender 克隆
- 下游：receive loop、heartbeat、控制/数据调用、诊断
- 上游：持锁者只做内存操作，不跨 I/O、不发送阻塞消息
- 上游是否干净：**是。** `pending_requests` 在锁内插入、锁外 enqueue；
  `dispatch_response` 在锁内 take、锁外 `send`；`fail_all_pending` 在锁内
  drain、锁外 send；`lifecycle` 只在状态转换时短暂持有；`transport state`
  只在连接/关闭/快照时短暂持有。
- 当前兜底：无；诊断全部 `try_lock`
- 历史：`bc8c0de6` / `50c7e805` 起；`4ea02505` 拆 transport。
- 归属：**A。** 不需要新预算；锁图见附录 A。

### [NC-18] notice `sync_channel(32)` 与 response `sync_channel(1)`

- 位置：`windows/network-core/src/gateway_connection/loops.rs`
  `start_receive_loop`；`gateway_connection.rs` `send_request_with_priority`
- 等待形态：notice 用 `try_send`（非阻塞）；response 用容量 1 的
  `SyncSender::send`
- 下游：receive loop、notice 分发线程
- 上游：notice 队列有空位；response 的接收者存在
- 上游是否干净：**是。** notice 满时 `try_send` 失败 -> `handle_disconnect`，
  是显式 fail-fast，不是背压。response 每个请求只 `send` 一次，容量 1，
  接收端在 `GatewayResponseFuture`，不会满；接收端已 drop 时返回 Err 并忽略。
- 当前兜底：`notice_queue_depth` / `notice_handler_in_flight` 快照
- 历史：`bc8c0de6` 起；`f572e8cc` 保留。
- 归属：**A。** 已有探针；无需新预算。

### [NC-19] receive loop / notice 线程 / io driver 的阻塞读

- 位置：`windows/network-core/src/transport_client.rs` `recv_payload`；
  `transport_client/io_driver.rs` `run_driver` / `poll.poll(..., None)`；
  `gateway_connection/loops.rs`
- 等待形态：mpsc `recv()`；mio `poll` 无 timeout；socket read
- 下游：连接读线程、notice 线程、io driver
- 上游：socket 可读 / waker / `TransportClient::close` 的 `shutdown`
- 上游是否干净：**是。** `close()` 会 `shutdown(Shutdown::Both)`，io driver
  从 poll 返回并退出；退出时 drop `incoming_tx`，读线程 `recv()` 返回 Err。
  notice 线程在 sender drop 后 drain 完退出。这些线程都不被 join，属于
  detached；不会有人等它们，所以不构成 join 环。
- 当前兜底：`driver_state` / `last_read_progress_age_micros` /
  `inbound_pending` 快照
- 历史：`cacc6aa1` 改成 mio readiness pump；`4ea02505` 拆 transport。
- 归属：**A。** 已有探针；无需新预算。

### [NC-20] `SessionCloseNotice` 的 1 秒 flush

- 位置：`windows/network-core/src/gateway_connection/session.rs`
  `send_session_close_notice_and_wait`；`gateway_connection.rs`
  `send_urgent_control_and_wait`
- 等待形态：`completion_rx.recv_timeout(remaining)`；
  `SESSION_CLOSE_FLUSH_TIMEOUT = 1 s`
- 下游：`DiskSession::close`、`ReconnectSession::close`、
  `close_open_session` / `close_recovered_session`
- 上游：io driver 把完整帧交给 socket 后 `completion.send(())`；或 deadline
- 上游是否干净：**是。** `enqueue_until` 先消耗 deadline；`remaining` 为零
  直接返回 `outbound-queue-timeout`；io driver 在帧完成或 TLS 输出排空后
  `completion.send`。超时返回错误，调用方（close 路径）都忽略结果并继续
  `clear_session`。
- 当前兜底：1 s；`current_frame_priority` / `tls_output_pending` 快照
- 历史：`d2f28ca4` 统一 session close notice；`f572e8cc` 保留 1 s 预算。
- 归属：**A。** 无需新预算；可补 close notice 的等待阶段。

## 4. 行动计划

### 4.1 A 类：预算与探针

#### 4.1.1 为什么 BackendRust 必须先有阶段快照

现有 `appkernel-disk-wait` probe（`windows/yddr/product/src/budget.rs`
`register_appkernel_budget_probe`）采样的是
`BackendDiagnosticHandle::try_worst_disk_wait_state()`，而后者只调用
`AkQueryDiskWaitState`。AppKernel 的阶段只有
`RemoveDiskRetry / StopWorkersJoin / HostCallbackDrain / StopWorkersRejoin /
SessionSweep / Teardown`，完全看不到 BackendRust 自己的等待。结果是：

- close 卡在 `join(commit_thread)` 时，AppKernel 没有在拆盘，probe 显示 idle；
- remove 卡在 `wait_for_media_instance` 时，AppKernel 已经做完 `AkRemoveDisk`，
  probe 也显示 idle；
- adopt 卡在 `media.adopt_pending` 或 `report` 时，probe 看不到；
- staging backlog 卡在 Condvar 时，probe 看不到；
- `docs/projects/driver/testing.md` 写的“BackendRust 在 `AkRemoveDisk` 前后写
  阶段文件”在仓库里没有实现。

因此需要一个 **BackendRust 本地阶段快照**，与 AppKernel 阶段快照并列，由
`BackendDiagnosticHandle` 非阻塞读取。

#### 4.1.2 建议的字段

在 `windows/BackendRust/src/types.rs` 增加：

```rust
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct BackendWaitSnapshot {
    pub available: bool,
    pub stage: u32,
    pub role: u8,             // 0 none / 1 control / 2 commit / 3 signal
                              // 4 read-callback / 5 write-callback
                              // 6 diagnostics / 7 event-poll
    pub target_id: u32,
    pub generation: u32,      // 每次 stage 切换 +1，用于判断快照是否连贯
    pub started_micros: u64,  // 单调时钟起点
    pub elapsed_ms: u64,
    pub value0: u64,          // 语义随 stage，见下表
    pub value1: u64,
    pub value2: u64,
    pub close_phase: u8,      // 0 idle / 1 closing / 2 closed
    pub creating: bool,
    pub removing: bool,
}
```

在 `BackendDiagnosticSnapshot` 增加同源字段（`wait_available`、
`wait_stage`、`wait_role`、`wait_target_id`、`wait_generation`、
`wait_elapsed_ms`、`wait_value0..2`、`close_phase`），并给
`ManagedDiskSnapshot` 增加每盘字段：

```rust
pub wait_stage: u32,
pub wait_elapsed_ms: u64,
pub media_copy_active: bool,
pub direct_writes: u32,
pub media_readers: u32,
pub backlog_pending: u32,
pub backlog_limit: u32,
```

#### 4.1.3 建议的阶段编号与 value 语义

| stage | 名称 | 等待点 | debug 预算 | value0/1/2 |
| --- | --- | --- | --- | --- |
| 0 | Idle | — | — | — |
| 1 | CloseWaitOwner | BR-01 | 30 s（close 全链） | phase / 0 / 0 |
| 2 | CloseWaitCreateGate | BR-02 | 5 s | creating / 0 / 0 |
| 3 | CloseJoinSignal | BR-03 | 1 s | queue depth / 0 / 0 |
| 4 | CloseJoinCommit | BR-04 | 10 s | 通道中剩余 job / 0 / 0 |
| 5 | RemoveWaitOwner | BR-05 | 30 s | 当前 owner role / 0 / 0 |
| 6 | RemoveCallAppKernel | BR-16 | 5 s | opcode / target / 0 |
| 7 | ReleaseWaitMediaInstance | BR-06 | 2 s | media_copy_active / 0 / 0 |
| 8 | ReleaseWaitDirectWrites | BR-07 | 2 s | direct_writes / 0 / 0 |
| 9 | AdoptTakeOwnership | BR-08 | 2 s | media_readers / WouldBlock / 剩余 ms |
| 10 | AdoptWriteback | BR-09 | 5 s | 写回片段数 / 已用 ms / 0 |
| 11 | CommitWaitLease | BR-12 | 2 s | media_readers / 自旋次数 / 剩余 ms |
| 12 | StageWaitBacklog | BR-10 | 3 s | pending / limit / 是否超时放行 |
| 13 | ReadWaitMediaCopy | BR-11 | 2 s | media_copy_active / 自旋次数 / 0 |
| 14 | ReadWaitLease | BR-13 | 2 s | direct_writes / media_readers / 0 |
| 15 | CreateCallAppKernel | BR-02 | 5 s | target / 0 / 0 |
| 16 | NotifyCallAppKernel | BR-16 | 5 s | opcode / target / 0 |
| 17 | SnapshotQuery | BR-15 | 1 s | target / 0 / 0 |
| 18 | ProcessExitJoinSignal | BR-18 | 1 s | 0 / 0 / 0 |

“debug 预算”建议用 `#[cfg(debug_assertions)]` 分支在等待循环里检查，超过时
`debug_assert!` / `DebugBreak` 等价物（Rust 侧可用
`std::panic::panic_any(BackendWaitBudgetExceeded{...})` 或
`debug_assert!`）；release 分支不改变现有等待语义（A 类是“上游必然推进”，
不是靠超时返回）。

#### 4.1.4 存储与置位方式

- `Inner` 增加一个 lock-free 的 `wait: AtomicWaitSlot`（`stage: AtomicU32`、
  `generation: AtomicU32`、`started_micros: AtomicU64`、`role: AtomicU8`、
  `value0..2: AtomicU64`）。`BackendDiagnosticHandle::try_snapshot` 直接读，
  不取任何可能被卡住的锁。
- `DiskRuntime` 增加同构的 `AtomicWaitSlot`，用于每盘阶段
  （`ReleaseWait*` / `Adopt*` / `CommitWait*` / `StageWait*` / `ReadWait*`）。
  `try_worst_disk_wait_state` 把每盘 stage 与 AppKernel stage 一起取
  `elapsed_ms` 最大值，返回统一结构。
- 等待点用 RAII guard：

```rust
let _wait = WaitProbe::enter(&inner.wait, Stage::CloseJoinCommit, Role::Control)
    .with_value0(pending_jobs as u64);
```

  `Drop` 清 stage（`generation` 不重置，只 +1），这样嵌套等待（close →
  remove → release）在最内层停留时，外层阶段会被内层覆盖；诊断看到的是
  “当前最内层等待”，而不是历史栈。若需要历史栈，可再加一个
  `parent_stage` 字段，但第一版不必。
- 所有 `expect("... poisoned")` 的锁在等待前不要跨 `WaitProbe`；
  probe 只是原子写，不引入新的锁。

#### 4.1.5 注册位置

1. `windows/BackendRust/src/runtime/diagnostics.rs`
   - `BackendDiagnosticHandle::try_snapshot` 填 `BackendDiagnosticSnapshot`
     的新字段。
   - 新增 `try_worst_wait_state() -> Option<BackendWaitSnapshot>`：取
     `Inner.wait`、所有 `DiskRuntime.wait`、AppKernel 的
     `AkQueryDiskWaitState`，按 `elapsed_ms` 取最大；全部 `try_lock` /
     原子读，不阻塞。
2. `windows/BackendRust/src/types.rs`：新结构体与枚举、每盘快照字段。
3. `windows/BackendRust/src/runtime/mod.rs` / `model.rs`：`AtomicWaitSlot`
   的定义与初始化。
4. `windows/yddr/product/src/budget.rs`：新增
   `register_backend_wait_probe(handle: BackendDiagnosticHandle)`，调用
   `handle.try_worst_wait_state()`；预算按 stage 取 5 s（控制/拆除）、
   2 s（租约）、3 s（backlog）。保留现有 `register_appkernel_budget_probe`，
   两者都注册。
5. `windows/yddr/product/src/snapshot.rs::backend_product_snapshot`：在现有
   `entry(1..32)` 之后追加 33..45（`wait_available`、`wait_stage`、
   `wait_role`、`wait_target_id`、`wait_generation`、`wait_elapsed_ms`、
   `wait_value0..2`、`close_phase`、`creating`、`removing`）。只追加，不改
   已有 index。
6. `windows/rust-cli/src/cli/host/mod.rs` 与
   `windows/tauri-client/src-tauri/src/state/client_state.rs`：在现有
   `register_appkernel_budget_probe(context.diagnostic_handle())` 旁增加
   `register_backend_wait_probe`。
7. `windows/BackendRust/BackendRust-SDK文档.md` §7：把 `BackendDiagnosticHandle`
   新增字段、阶段编号和“调试阈值不是取消点”写进公开契约。

#### 4.1.6 host-media 的探针

`NetworkMediaInner` 增加一个 lock-free 的 `MediaWaitSlot`（不依赖 YDDR）：

```rust
pub struct NetworkMediaWaitSnapshot {
    pub drain_phase: u8,       // 0 idle / 1 session-gate / 2 sync-gate
                               // 3 cache-flush / 4 adopted-poll / 5 cache-drop
    pub drain_elapsed_ms: u64,
    pub adopted_pending: u32,
    pub sync_gate_held: bool,
    pub release_drained: bool,
    pub discard_pending: bool,
    pub cache_busy: bool,
    pub worker_blocked: bool,  // adopted worker 在 write_adopted_direct 内
    pub last_error_kind: u8,
}
```

- `NetworkMedia::diagnostic_handle()` 返回 `Weak<NetworkMediaInner>`。
- `NetworkMediaInner` 在 `drain_for_release` 的每个子阶段和
  `run_adopted_worker` 的写调用前后置位。
- `windows/yddr/product/src/snapshot.rs` 增加
  `snapshot_source::NETWORK_MEDIA = 6` / `snapshot_kind::NETWORK_MEDIA = 8`，
  在 `MediaDiagnostics::register_snapshot_providers` 之外单独注册一个
  provider（或者让 `MediaDiagnostics` 的实现接收
  `NetworkMediaDiagnosticHandle`）。
- 不需要给 host-media 引入 YDDR 依赖；probe 由 product 侧采样。

#### 4.1.7 network-core 的探针缺口

现有 `GatewayConnectionDiagnosticSnapshot` 已有 pending 数量/年龄、outbound
三条队列深度/年龄、heartbeat 时长、transport 的 `driver_state` /
`last_read_progress` / `last_write_progress` / `inbound_pending`；
`DiskSessionDiagnosticSnapshot` 已有 `reconnect_state` / `generation` /
`attempt_count` / `blocked_io` / `terminal_error_kind`。缺的是：

- `IoGate`：`paused`、`active`、等待 `enter` 的线程数；
- `control_lane`：当前 owner 的 opcode、已持有时间；
- 单笔 pending 的 opcode 分布（现在只有最老一笔的 opcode）；
- `wait_for_binding` 的当前 attempt 与最近失败原因（`last_restore_failure`
  已有内部字段，未投影到快照）。

建议在 `try_diagnostic_snapshot` 里增加上述字段，仍然只做 try_lock / 原子读。
预算：`io-gate-pause` 5 s、`control-lane` 20 s（3 次 5 s 控制 + describe）、
`binding-wait` 不设硬预算（C 类），只在 `blocked_io > 0` 且持续超过
30 s 时记 incident。

### 4.2 B 类：必须修的上游

按依赖顺序修，前三条是同一个根因的不同表现：

1. **拆除前先取消数据面（R1/R2，BR-04/05/06）。**
   - 在 `remove_disk_runtime` 进入 `AkRemoveDisk` 之前、在 `close_inner`
     进入 `join(commit_thread)` 之前，调用一个显式的
     “cancel/quiesce logical session”动作：
     - 对网络盘：关闭 logical session（Auto 会话的 `DiskSession::close`），
       或新增一个 `DiskSession::quiesce`：置 closing、失败所有 pending、
       `wait_for_binding` 返回 `SessionUnavailable`，但保留可重挂所需的
       endpoint/session 信息；
     - 对文件/内存盘：不需要。
   - 这样 `wait_for_binding` / `pending.recv` 会在有限步内失败，commit 线程
     和 AppKernel worker 才可能退出。
   - 注意 `docs/projects/driver/README.md#停机与拆盘边界` 已经把“关闭会话”
     写成唯一出口；当前实现只是没有在 remove 路径上执行它。
2. **adopted worker 不持强 `Arc<NetworkMediaInner>` 跨阻塞调用（R3，HM-05）。**
   - `Weak::upgrade()` 只用于读取 `discard_requested` / clone `DiskSession`
     和 `sync_gate` 引用；不要持有整个 `inner`。
   - `Drop` 用一个独立的 `cancel: Arc<AtomicBool>` + `session: DiskSession`
     clone 先关闭会话，不等强引用归零。
   - 每轮循环开头检查 `stop`（即使队列非空），避免 Drop 后继续重试。
3. **`drain_for_release` 的 deadline 前置（HM-01）。**
   - 先算 deadline，再 `ensure_currently_usable(remaining)`；不可用直接返回
     false，让 inner Drop 关闭会话。
4. **commit 租约超时后必须重试或隔离（BR-10/BR-12）。**
   - `commit_disk_runtime_staging` 返回 false 时，`run_commit_loop` 把
     `CommitJob` 放回一个有界重试队列（带退避、次数上限），或把该盘置
     `Broken` 并拒绝后续写；不能留下 final-committed 但未落媒体的记录。
   - 这样 `release_backlog_locked` 最终会推进，staging backlog 的 3 s 放行
     不会变成常态。
5. **BackendRust 不持 runtime / create_gate / session 锁跨控制 FFI（BR-02/16/17）。**
   - `notify_managed_disk_data_changed_with`：锁内取 handle（新句柄表下
     `lookup+pin`），放锁后调 `AkQueryDiskState` / `AkNotifyDiskDataChanged`，
     返回后按 `Arc::ptr_eq` / 句柄代次复核。
   - `report_managed_disk_staging_adopted`：同样在锁内取 handle，放锁后调
     `AkReportStagingAdopted`。`media_copy_active` 不要在 report 期间被当成
     “不可回收”的唯一依据：report 是 ack 路径，必须有自己的控制预算，否则
     一次停答的 ack 会让 release 永远等不到实例。
   - `open()`：只在锁内交换 session 数值/状态，`AkOpen` 放锁外，成功后短锁
     安装；`AkOpen` 内部也会做 `AkProtocolQueryKmdfInfo` /
     `AkProtocolQueryScsiInfo`，不可当成本地快操作。
   - `try_create_managed_disk`：`create_gate` 只包住 map 插入与 `creating`
     状态；`AkCreateDisk` 放门外，返回后用短锁安装 handle 或回滚。
6. **Discard 的 `Cache::drop` join 必须可取消或有界（R4，HM-07）。**
   - 如果产品要求“主动拔出保留 Auto 会话”，就不能在 Drop 里无界 join
     cache worker；给 `Cache::drop` 一个 deadline（超时泄漏 worker 并记
     incident），或给 `DiskSessionAtIo` 一个 cancel token，让 `write_at` /
     `read_at` 在 Drop 时立即失败。
   - 如果接受“冷拔后必须重连”，则在 Drop 前无条件 `session.close()`，简单
     且与数据面契约一致。

### 4.3 C 类：显式超时/明确记录

- **NC-01（DNS/多地址 connect）**：把 `ToSocketAddrs` + 多地址 connect 放进
  共享 `BootstrapBudget`，或在 `transport.md` 明确写出“5 s 只覆盖 TLS/Hello，
  DNS/TCP 可能更久”。当前代码是每地址一个 5 s，且 DNS 无界。
- **NC-03（数据面 pending）**：不加单笔 I/O 超时；在文档和 YDDR 里明确
  “对端停答只能靠心跳断链或关闭会话收口”，并投影 `oldest_request_age_micros`。
- **NC-13（`wait_for_binding`）**：保持无期限；把“拆除前关闭会话”写成 D 契约，
  并由 `blocked_io` 探针观察。
- **NC-16（endpoint acquire）**：`entry.state` Mutex 被持有跨 `connect()`；要么
  把 connect 移到锁外，要么在文档里承认其他 acquirer 的 Mutex 等待不受 5 s
  Condvar 约束。
- **HM-08（host-media 数据面）**：同上，不要在这一层加超时。
- **HM-09/10（RawFileMedia 文件 I/O）**：本机文件 I/O 不设超时，记录“坏卷/
  网络文件系统会表现为 Drop 不返回”；如果产品要求可退出，必须把文件 I/O
  移到可取消的 worker，而不是给锁加超时。

### 4.4 D 类：必须写下的契约

1. **`BackendContext::close()`（BR-01/04/06/07）**
   - 返回前必须完成：signal/commit 线程退出、所有盘 worker 已 join、所有
     media 已交给调用方或析构、staging 已按 Discard 收口。
   - 收不干净就不返回；不允许为了退出而提前释放 media / runtime。
   - 关闭的**唯一**出口是“关闭 logical session + 完成所有在途 I/O 的失败
     返回”；如果该动作没有发生，close 的等待是无期限的。
   - 第二个 close 调用者等待 owner；owner 卡住时它也卡住，这是同一契约。
2. **`release_disk_media`（BR-06/07/09/19）**
   - `media_copy_active` 必须为 false、`direct_writes` 必须为 0、
     `media_readers` 必须为 0（按 AppKernel join 契约）才拿 media。
   - 等待没有超时；不满足就不返回 `Ok(None)`。
   - `media_readers` 当前没有显式等待，契约是“`AkRemoveDisk` 返回即已归零”；
     如果未来允许不 join worker 的拆除，这条必须改成显式等待。
3. **adopt 两阶段（BR-08/09）**
   - 第一阶段（所有权转移）受 `STOP_ADOPT_TIMEOUT = 2 s` 约束；
   - ack 之后执行的 `adopt_pending` 写回不受该预算约束，失败只记日志；
   - `media_copy_active` 的释放必须在写回之前或由 media 独立 worker 负责，
     不能把拆除等待绑在写回上（修 B 后写进契约）。
4. **进程退出（BR-18）**
   - `BackendContext::drop` 不调用 `close()`，不 join commit，不调用
     `AkClose`，不析构仍可能被 worker 引用的 media；只停 signal、丢 sender、
     放弃未提交数据。所有“干净退出”必须显式 `close()`。
5. **`RawFileMedia::adopt_pending`（HM-10）**
   - ack 后的同步写回 + `FlushViewOfFile` + `sync_all` 不设超时；
   - 失败只记日志（ack 已发）；TargetRemoved 的同步接管失败把记录放回 staging。
6. **`NetworkMedia::drop`（HM-02/07）**
   - Adopt：先 cache flush，再 adopted 队列清零；失败返回未排空并关闭会话。
   - Discard：立即丢弃，不等待网络；但不能因此让 `Cache::drop` 的 join 无界
     ——要么关闭会话，要么给 join 一个 deadline/泄漏契约。
7. **`close()` 不可重入（BR-01）**
   - 不允许在 close owner 线程内再次调用 `close()`；否则会在 `CloseGate`
     上等自己。当前代码没有防护，写成契约。

## 5. 交叉引用

### 5.1 与 `docs/tmp/2026-12-06-akdisk-handle-refactor.md`

- 句柄表/refcount 解决的是**对象寿命**（B1 query-after-free、B2 二次 remove、
  B3 create/sweep），不解决本文件的阻塞等待。`AkDiskLookupPin` 能让查询在
  remove 后安全返回 `NOT_FOUND`，但 `wait_for_binding`、`pending.recv`、
  `media_copy_active` 仍在原地。
- 该文件 §2.4（B6）已修“门外读 session”；本文件 BR-02/BR-17 指出修法只覆盖
  了 session 数值，没有覆盖“持 `create_gate` / `session` 锁跨
  `AkCreateDisk` / `AkOpen` 的无界控制调用”。
- 该文件 §2.5 B8（`removed` 提前返回 vs `release_disk_media` 并发）与 BR-05
  是同一窗口：`removed = true` 后第二个 remover 返回 `Ok(None)`，而第一个
  remover 还在 `release_disk_media`。第 5 节开放项 7 仍未定夺；本文件建议
  在修 R1/R2 时一并把 `removed` 的边界对齐到 release 完成。
- 该文件 §1.5 Q12-Q16 列出 `remove_disk_runtime`、`release_disk_media`、
  notify/report 的句柄使用；本文件 BR-15/16/17 在其上补“锁持有范围”的维度：
  lookup+pin 不能替代“放锁后调 FFI”。
- 该文件 §1.5 R1/R2 诊断路径的 `handle != 0` 检查在句柄表落地后可简化；本
  文件建议同时给诊断加 `wait_stage`，否则 handle 安全了但“卡在哪”仍不可见。
- 该文件 §4.3 BackendRust 改动清单第 4 条（`NOT_FOUND` 收口）与 BR-05 相关：
  `NOT_FOUND` 应视为已删除，不要保留 handle 重试。

### 5.2 与 `docs/protocols/network/*.md`

- `transport.md`：TCP + TLS + Hello 共用一个绝对 deadline；本文件 NC-01 记录
  DNS 与多地址 connect 仍是独立 5 s，`docs/progress/2026-12-05.md` §5 也承认
  这个缺口。
- `data-plane.md`：单笔 `ReadAt/WriteAt` 最大 64 KiB；协议本身不定义单笔超时。
  本文件 NC-03/13 与 HM-08 按此把数据面等待归到 C，并要求“关闭会话”作为
  回收出口。
- `client-gateway.md#SessionPause` / `#CompactRenegotiate`：pause 前已发出的
  请求继续有效，响应可扣到 resume 之后；`CompactRenegotiate` 有 5 s 控制预算。
  本文件 NC-07/08/09 的 `IoGate` / writer gate 行为要与这两段一致；R6 是
  “pause 等编码段 + normal 队列满”没有在协议里体现的实现风险。
- `gateway-storer.md`：storer 在 renegotiate 前等 `dataPending` 归零，close
  barrier 开始时立即失败返回，不设任意超时。本文件 NC-10/12 的 client 侧
  `control_lane` 与 reconnect worker 不与这个等待共享预算，不要把它当成本地
  超时点。
- `data-plane.md#SessionCloseNotice`：notice 是单向、不等回复；client 自己要
  决定是否等在途 I/O。本文件 HM-01/07、NC-13 正是“client 侧没等对次序”的
  具体位置。

### 5.3 与驱动/宿主契约

- `docs/protocols/driver-app/close-invariants.md`：
  - I1/I2 支撑 BR-07 `direct_writes` 与 BR-19 `media_readers` 的“join 后应为 0”；
  - I8/release 无限等待支撑 BR-06/18 的 no-return；
  - §5.9“App 侧 notify/report 不要重新取会话生命周期门”解释了 BR-16 为什么
    不能取 LifecycleLock，但没有说明“持 runtime 读锁跨控制命令”同样会挡拆除。
- `docs/protocols/driver-app/io-lifecycle.md`：
  - 弹出路径 5 s 排水位、3 s `AdoptStagingAck`、2 s 应用侧接管；
    本文件 BR-08 的 2 s 与它对齐；
  - `AdoptStagingAck` 的 `remaining` 是 ack 时刻采样，本文件 BR-09/HM-10 的
    “ack 后写回无期限”与它一致。
- `docs/projects/driver/README.md#停机与拆盘边界`：
  - “拆盘/停机等待宿主回调排空是无期限的”“资源回收依赖关闭会话，而不是
    单笔读超时”。这是 R1/R2 的契约依据，也是本文件建议“remove 前先关闭
    会话”的直接来源。
- `docs/projects/rust-cli/network.md#数据面超时边界`：
  - 数据面不设 deadline、心跳证明活性、关闭会话让在途 I/O 失败返回；
    本文件 NC-03/13、HM-01/07/08 都以此为准，不建议加单笔超时。
- `docs/projects/rust-cli/network.md` / `docs/projects/tauri-client/network.md`：
  - `reconnect=true` 时 RouteLost 只暂停 session，不拔盘；主动拔出保留 Auto
    logical session。这是 R2/R3/R4 在产品路径上真实可达的原因。
- `docs/projects/driver/testing.md`：
  - `docs/projects/driver/testing.md` 写的 BackendRust 阶段文件不存在；本文件 §4.1 的阶段快照可以
    替代它，或者至少要让文档与实现一致。
- `docs/progress/2026-12-03/第二轮审计.md` #5：已经指出“读回调在持锁时进
  `wait_for_binding`”；`d27ffcd6` 只把媒体读移到锁外，等待本身仍无界
  （BR-11/NC-13）。
- `docs/progress/2026-12-03/第三轮审计.md`：读/直写双计数与
  `MEDIA_LEASE_WAIT` 的来源；本文件 BR-12/13 在其上补失败后不重试的缺口。
- `docs/progress/2026-12-03/第四轮审计.md` P1-1：确认成功路径
  `direct_writes == 0`，支撑 BR-07 的 D 契约；同轮的 adopt 锁外写回是
  BR-09 的前史。
- `docs/progress/2026-12-03/第五轮审计.md` R5-BR-P0-1（TIMEOUT 后仍释放
  media）、R5-BR-P1-1（open/CloseGate）、R5-RH-P1-1（drain fallback）分别
  对应本文件 BR-06/BR-01/BR-17、HM-01/07；三者的“为什么没修”都在本轮
  转成了等待收敛问题。
- `docs/progress/2026-12-05.md` §2/§3：`wait_for_media_instance` /
  `wait_for_direct_write_targets` 改无界、`SyncGate` 与 cache-first adopt
  的直接来源。
- `windows/BackendRust/BackendRust-SDK文档.md` §7.1：当前已写“无限等待
  `media_copy_active` / `direct_writes`”，但缺“关闭会话是出口”和本文件
  §4.1 的新探针字段。
- `docs/tmp/2026-12-06-wait-convergence-driver.md` / `-host.md` /
  `-server.md` / `-yddr.md`：本文件不重复驱动 AppKernel 内部 join、宿主命令
  线程、server sessionio、YDDR 快照 worker 的逐条统计；只在跨层边界引用。

## 附录 A：锁嵌套与锁顺序

| 顺序 | 外层 → 内层 | 位置 | 说明 |
| --- | --- | --- | --- |
| 1 | `runtime`（读/写）→ `slot_buffers` | callbacks / staging | 所有回调先拿 runtime 再拿 slot 池 |
| 2 | `runtime`（读/写）→ `backlog.pending` | callbacks / staging / snapshot | `wait_for_staging_space` 先放 runtime 再拿 backlog，不构成反向 |
| 3 | `runtime.write` → `disk_runtimes` | `PendingAdoption::finish` | 唯一一处；另一侧没有 map→runtime 的持有者 |
| 4 | `create_gate` → `session` → `disk_runtimes` | `try_create_managed_disk` | 门内读 session 是 B6 的修法 |
| 5 | `session` → `close_gate.phase` | `open()` | close owner 不持 phase 等 session；无 ABBA |
| 6 | `close_gate.phase` → `create_gate` | `close()` 顺序 | phase 在进入 `close_inner` 前已释放 |
| 7 | `commit_sender` → mpsc | `enqueue_commit` | mpsc 无界，send 不阻塞 |
| 8 | `disk_runtimes` → 克隆 `Arc` | `snapshot_disk_runtimes` / `find_disk_runtime` | map 锁在返回前释放，之后才取 runtime 锁 |
| 9 | `sync_gate.state` → cache 内部 | `run_adopted_worker` / drain | host-media 侧；cache 不回调 host-media |
| 10 | `entry.state` → 外部 connect | `acquire_with_setup_and_phase` | 没有其他锁嵌套；connect 是唯一外部等待 |
| 11 | `runtime.state` / `sessions` / `matrix` 短锁 | reconnect / network_runtime | 均不跨外部 I/O；`wait_for_current_binding` 特意在会话锁外读 runtime |

需要避免的嵌套（当前代码已满足，但修 B 时不要引入）：

- 持 `runtime.read` 调 `AkNotifyDiskDataChanged` / `AkReportStagingAdopted`
  （BR-16）；
- 持 `session` 调 `AkOpen`（BR-17）；
- 持 `create_gate` 调 `AkCreateDisk`（BR-02）；
- 持 `sync_gate` 做网络直写（HM-05 当前如此，修 B 时要么允许，要么让
  Drop 可取消）；
- 持 `runtime.write` 等 `media_copy_active` 或 `direct_writes`（当前没有，
  不要加）。

## 附录 B：历史索引

| 等待点 | 引入/最近改动 | 历史结论 |
| --- | --- | --- |
| `CloseGate`（BR-01） | `ae0281c6` 引入；`5505f72f` 修 phase | 第五轮 R5-BR-P1-1 只修 open/CloseGuard，没有预算 |
| `create_gate`（BR-02） | `5505f72f` 引入；`f572e8cc` 加 `creating` | B6 门内读 session 已修；门跨 FFI 未处理 |
| signal join（BR-03） | `8e7d3a83` 起 | 一直是 100 ms 轮询 + 无界 join |
| commit 通道/join（BR-04） | `8e7d3a83` 起；`658f40b5` 拆 adopt | closing 不打断 commit |
| `removing` 轮询（BR-05） | `5505f72f` | 只等 owner，不设预算 |
| `wait_for_media_instance`（BR-06） | `dafe43b7`（2 s）→ `f572e8cc`（无界） | 2026-12-05 决策改无界 |
| `wait_for_direct_write_targets`（BR-07） | `6f139f17`（2 s）→ `f572e8cc`（无界） | 同上 |
| adopt 两阶段（BR-08/09） | `658f40b5`；`ae0281c6` 定 2 s；`f572e8cc` ack 先于写回 | 写回仍占 `media_copy_active` |
| staging backlog（BR-10） | `ddd68f30` 引入 3 s；`0c123d24` 拆模块 | 失败路径不重试，3 s 后越过 limit |
| `media_copy_active` 读门（BR-11） | `dafe43b7`；`6f139f17` 加租约 | 第二轮审计只修锁范围 |
| commit 租约（BR-12） | `1687cbe0` 引入 2 s；`dafe43b7` 锁外拷贝 | 超时不重试 |
| 读租约（BR-13） | `6f139f17` | 第三轮审计修复 |
| notify/report 持锁 FFI（BR-16） | `3d15a74e` / `448bd86e` | 第五轮 R5-BR-P0-1 讨论 TIMEOUT/UAF，未讨论持锁 |
| `open()` session 锁（BR-17） | `8e7d3a83`；`5505f72f`/`f572e8cc` 修 phase | 临界区未缩小 |
| 进程退出（BR-18） | `5505f72f` | 有意不 close/不 join |
| `drain_for_release`（HM-01/02） | `e4cff15e`/`7200051d`；`f572e8cc` 重写顺序 | ensure_usable 在 deadline 之前 |
| adopted worker（HM-05/06） | `e4cff15e`/`7200051d`；`f572e8cc` 加 gate/discard | 强引用 + 无期限写从引入起 |
| `Cache::drop` join（HM-07） | `e4cff15e` 起 | Discard 可跳过 close，join 无期限 |
| `RawFileMedia` 锁（HM-09/10） | `e4cff15e`；`658f40b5` 传播 flush 错 | 文件 I/O 无超时 |
| bootstrap（NC-01） | `f572e8cc` 合并 TLS/Hello 5 s | DNS/多地址仍是缺口 |
| heartbeat（NC-02） | `bc8c0de6` 起 | 全栈活性来源 |
| 数据面 `pending.recv`（NC-03） | `bc8c0de6`；`fceed1ea` 拆 send/recv | 无单笔超时 |
| 控制 5 s（NC-04/11/20） | `bc8c0de6`；`d2f28ca4` | 有预算 |
| outbound normal 队列（NC-05） | `50c7e805`/`4ea02505`；`f572e8cc` 阻塞满队列 | 靠心跳关连接做出口 |
| urgent 队列（NC-06） | `76fb2494`；`f572e8cc` 严格优先 | 有 5 s 预算 |
| `IoGate`（NC-08/09） | `9421557b`；`fceed1ea` 加 active 排空 | 无 deadline，靠 heartbeat |
| `control_lane`（NC-10） | `c01a9767` | 每步 5 s，串行 |
| reconnect worker（NC-12） | `c01a9767`；`d27ffcd6`；`2d88ac9e` | 谓词锁内更新，无丢唤醒；panic 不重启 |
| `wait_for_binding`（NC-13） | `c01a9767`；`d27ffcd6` | 设计为无期限 |
| `wait_for_current_binding`（NC-14） | `d28da921`/`c01a9767`；`abbe42b1` | 5 s + 25 ms 轮询 |
| endpoint acquire（NC-16） | `d27ffcd6`；`abbe42b1` | state Mutex 跨 connect |





