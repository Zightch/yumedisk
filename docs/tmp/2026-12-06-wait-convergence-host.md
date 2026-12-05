# 宿主进程侧等待收束覆盖面（2026-12-06）

本文件统计 `windows/rust-cli/src/**` 与 `windows/tauri-client/src-tauri/src/**` 中
**本地互相并发调用产生的阻塞等待**，逐条追溯上游是否已经干净收束。

- 只做只读统计，不改代码、不跑构建。
- 不深入 `windows/yddr/src/**`；YDDR 内部等待见
  [`2026-12-06-wait-convergence-yddr.md`](./2026-12-06-wait-convergence-yddr.md)。
- BackendRust、AppKernel、network-core、host-media 只在“宿主调用它时会不会返回”
  这一层引用其公开契约，不重复它们的内部审计。
- 行号一律不写；位置只写到路径 + 模块/函数。

## 0. 收束判据与分类

上游产出干净行为：上游在有限步内**必然**把下游等待的条件推进为真，不依赖下游先归还
下游正在等的东西（不存在等待环），也不依赖外部再做一个动作。

收束之后，下游只允许两类等待：

1. debug 构建有 fail-fast 预算，且能非阻塞看到卡在哪一阶段；
2. release 无界，但由上游干净性保证必然返回。

分类：

- **A**：上游已干净；等待可以保留无界，只需补预算/诊断覆盖；
- **B**：上游不干净（有缺陷）；必须先修上游；
- **C**：外部/网络/UI/文件系统依赖，需要显式超时或明确记录；
- **D**：no-return 契约；收不干净就不返回，必须写下契约。

## 1. 结论摘要

| 分类 | 数量 | 条目 |
| --- | --- | --- |
| A | 8 | HOST-05、14、16、19、30、31、38、39 |
| B | 13 | HOST-01、02、08、13、17、18、20、21、23、26、27、29、37 |
| C | 14 | HOST-06、07、09、10、11、12、15、28、32、33、34、35、36、40 |
| D | 5 | HOST-03、04、22、24、25 |
| 合计 | 40 | — |

- **硬等待环 1 条**：tauri 退出线程 `shutdown_network` 抢 `network_client` 锁 ↔
  `update_disk` 持锁等待 `wait_for_binding`。见第 2 节 RING-1。
- **条件等待环 1 条**：rust-cli `nc` 命令持 `CliHost` 锁等待重连绑定 ↔ reaper 线程
  等同一把锁才能清理死会话。见第 2 节 RING-2。
- 其余跨线程等待都是单向链（宿主 → BackendRust → network-core/host-media → 外部），
  没有回到等待方的边。
- 最集中的风险不是“锁用得多”，而是**宿主业务锁被跨到无界等待里**：
  - rust-cli：`Arc<Mutex<CliHost>>` 跨 `cold_eject` / `context.close` / `nc renegotiate`；
  - tauri：`Mutex<DiskCatalogState>` 跨 `cold_eject` / `save_client_state` / network
    renegotiate；
  - tauri：`Mutex<NetworkClientState>` 跨 `renegotiate_compact` 的重连绑定等待。
- 已知结论的核对结果：
  - rust-cli 的 test watchdog 确为 500ms 巡检 + 默认 5000ms stall，但 watchdog 自己
    可能卡在 `print_status` 的后端快照里；`test stop` 的 5 秒只是轮询上限，真正
    `join()` 没有上限；
  - tauri 与 rust-cli 的 `diag stop` 都有 60 秒 lifecycle deadline，但
    `stop_with_cleanup_retry` 在失败且仍有 cleanup 时会**再跑一次 stop**，最坏是
    2×60 秒，不是恒定 60 秒；
  - tauri 退出目前确实是“先关网络、再停 YDDR”；这是代码保证的当前行为，不是
    文档幻觉。[YDDR 运行时](../../projects/yddr/runtime.md) §4 把它写成产品取舍；
    但 [第五轮审计工作](./第五轮审计工作.md) 的目标顺序是“先停 YDDR 采最终快照，
    再 shutdown 网络”，两者仍未统一。

## 2. 等待环清单

### RING-1（硬环）tauri 退出 ↔ 网络配置更新

```text
Tauri 退出线程
  RunEvent::Exit
  -> ClientState::shutdown_network
  -> Mutex<NetworkClientState>::lock                       [等锁]

Tauri 命令线程（update_disk）
  -> 持有 Mutex<NetworkClientState>
  -> session_ops::renegotiate_compact_profile
  -> DiskSession::renegotiate_compact
  -> DiskSession::current_binding
  -> ReconnectableSession::wait_for_binding
  -> Condvar 等待 binding / closing / terminal_error       [等重连或 closing]

唯一能制造 closing 的 shutdown_network 被这把锁挡在门外；
wait_for_binding 又不看 is_exiting，只等 binding/terminal。
服务器不可达且 Auto 重连不进入 terminal 时，两边永久互等。
```

- 位置：`windows/tauri-client/src-tauri/src/commands/disk/update.rs::update_disk`、
  `state/client_state.rs::shutdown_network`、`network/session_ops.rs::renegotiate_compact_profile`。
- 触发条件：磁盘的 cache/压缩档发生变化，且该网络盘正处于 Auto 重连、
  `current_binding()` 拿不到 binding。
- 影响：进程无法退出；`network_client` 锁后的所有命令、恢复协调器和
  `shutdown_network` 全部阻塞；没有超时或诊断出口。若 Tauri 把同步命令放在
  IPC 线程执行，这是真环；若它和退出事件同在主线程，则表现为 UI 先被
  `update_disk` 卡死、退出事件根本到不了，结果同样是不可退出。
- 归属：**B**。修法见 4.1 第 1 条。

### RING-2（条件环）rust-cli `nc` 重协商 ↔ reaper 清理

```text
shell 主线程
  -> 持有 Arc<Mutex<CliHost>>
  -> CliHost::renegotiate_network_compression
  -> NetworkMountRegistry::renegotiate_compact
  -> DiskSession::renegotiate_compact
  -> wait_for_binding                                      [等重连或 closing]

reaper 线程
  -> 等 Arc<Mutex<CliHost>>
  -> reap_dead_network_disks / remove_disk
  -> close_session_for_cleanup -> DiskSession::close       [制造 closing]
```

- 只有当网络层已经产生“需要 reaper 关闭”的 close notice，而 `wait_for_binding`
  尚未看到 terminal_error 时，才形成真正的互等；如果 terminal_error 已经写入，
  `wait_for_binding` 会自己返回，不算环。
- 位置：`windows/rust-cli/src/cli/shell/mod.rs::dispatch_command`（`nc`）、
  `cli/host/mount.rs::renegotiate_compact`、`cli/shell/reap.rs::start_dead_network_reaper`。
- 归属：**B**（条件性）。根因与 RING-1 同型：业务锁跨无界绑定等待。

### 没有发现的其它环

- `DiskCatalogState` → `NetworkClientState` → `CLIENT_CONFIG_LOCK` 的锁序在 tauri
  里一致；没有反向获取。
- `NetworkMountRegistry` 在 `close_sessions` / `renegotiate_compact` / `clear` 里都
  先克隆 session、释放注册表锁，再执行会触发回调的操作；`try_diagnostic_snapshot`
  用 `try_lock`。
- YDDR 的宿主快照 provider 全部走 `try_lock` / 原子读取（见
  [rust-cli/network.md](../../projects/rust-cli/network.md)），不反向拿宿主业务锁。
- rust-cli `TestManager` / `TestRun` 的锁都不被 BackendRust 或网络回调反向获取。

## 3. 逐条明细

### [HOST-01] `Arc<Mutex<CliHost>>` 业务锁被跨到后端拆除与重协商

- 位置：`windows/rust-cli/src/cli/shell/mod.rs::dispatch_command`；
  `cli/host/mod.rs::CliHost`；`cli/host/disk.rs::remove_disk`；
  `cli/host/mount.rs::renegotiate_compact`
- 等待形态：`Mutex`（宿主业务锁），同一把锁被主线程和 dead-network reaper 共享
- 下游：shell 主线程、`cli/shell/reap.rs` 的 reaper 线程、`run_shell` 退出路径
- 上游：当前持锁者。关键临界区包含 `cold_eject_managed_disk_with_media`、
  `context.close`、`renegotiate_compact`、`debug capture` 的文件写入
- 上游是否干净：**否**。`cold_eject` / `remove` 按 BackendRust 契约会无限等待在途
  媒体拷贝和直写目标归还；`renegotiate_compact` 在 Auto 会话上会无界等待
  `wait_for_binding`。锁本身不产生前进保证，持锁者卡住则所有下游永久卡住。
- 当前兜底：没有锁超时；只有 test watchdog（且仅 test 期间）间接观察“无进展”。
  debug 构建没有 `try_lock` 阶段输出。
- 历史：`0c123d24`（2026-10-20，CLI 模块拆分）引入 `Arc<Mutex<CliHost>>` 和 reaper；
  `5505f72f`（2026-12-04）把删盘/退出统一成 Discard；`f572e8cc`（2026-12-05）把
  `remove_disk` 切到冷拔入口。第五轮审计复核已记录“退出先关会话再拆盘”，但未把
  “业务锁跨无界拆除”单列。
- 归属：**B**。先缩锁：后端拆除、网络重协商、文件保存都不应在 `CliHost` 锁内做；
  至少让 `stop_dead_network_reaper` 不再无界 join 这把锁。

### [HOST-02] rust-cli reaper 线程停止时无界 join

- 位置：`windows/rust-cli/src/cli/shell/reap.rs::start_dead_network_reaper` /
  `stop_dead_network_reaper`
- 等待形态：`JoinHandle::join()`
- 下游：`run_shell` 主线程（退出第一步）
- 上游：`test-watchdog` 无关；这里是 `rust-cli-dead-network-reaper` 线程，循环每
  200ms 醒一次，检查 `stop` 后退出
- 上游是否干净：**条件性→否**。正常情况下 200ms 内必退出；但循环体在
  `reap_dead_network_disks -> remove_disk -> cold_eject` 里可以永久阻塞，
  此时 `stop` 标志已经置位也回不来。
- 当前兜底：无超时；`let _ = thread.join()` 忽略结果，主线程只能在 join 上等。
- 历史：`572cd051`（2026-05-17）引入死网络盘清理，`2ca0668b`/`0c123d24` 拆出
  reaper 线程与 join；没有过 deadline。
- 归属：**B**。reaper 的拆除必须在可取消/可丢弃路径上，或停止时用有界 join +
  显式泄漏报告。

### [HOST-03] `CliHost::shutdown` 的冷拔拆除序列

- 位置：`windows/rust-cli/src/cli/host/mod.rs::CliHost::shutdown`、
  `cli/host/disk.rs::remove_all_disks_for_shutdown`
- 等待形态：`BackendContext::cold_eject_managed_disk_with_media` /
  `context.close()`（内部 join / Condvar / 无限媒体等待）
- 下游：`run_shell` 退出线程
- 上游：BackendRust `remove_disk_runtime` / `release_disk_media` / `close_inner`
- 上游是否干净：**否，按契约是 no-return**。`BackendRust-SDK文档` §7.1 明确：
  拆除/释放会无限等待 `media_copy_active` 和 `direct_writes` 归还；AppKernel
  侧 release 构建 worker join 也无期限（debug 5 秒后关回调闸门再等）。
- 当前兜底：没有任何宿主预算；release 硬挂是既定失败表现。
- 历史：`0c123d24` 起是“关会话→拆盘→关 Backend”；`5505f72f` 统一为 Discard；
  `f572e8cc` 让单盘删除也走冷拔。第五轮审计的 P0/P1 修复把“返回即句柄已 retire”
  写进契约，但没有给宿主加预算。
- 归属：**D**。宿主必须把“退出可能不返回”写成契约；debug 下可用 AppKernel
  `AkDiskWaitStage` / YDDR `appkernel-disk-wait` probe 看到阶段，但不能假装能中断。

### [HOST-04] `BackendContext::close/open` 的 CloseGate 与 Condvar

- 位置：`windows/rust-cli/src/cli/host/mod.rs::CliHost::shutdown`、
  `cli/test/mod.rs::run_session_close_rounds` / `run_close_remove_lifecycle`；
  `windows/BackendRust/src/runtime/lifecycle.rs::close`
- 等待形态：`Mutex` + `Condvar`（第二个 `close()` 调用者等 owner 完成）
- 下游：任意调用 `close()` 的宿主线程；rust-cli 退出线程；test 线程
- 上游：第一个 `CloseGate` owner，推进 `close_inner`：停信号线程、join 提交线程、
  逐盘 `remove_all_managed_disks_internal`、`AkClose`
- 上游是否干净：**否，no-return**。owner 的每一步都可能被媒体等待或 `AkClose`
  卡住；等待者没有超时。
- 当前兜底：无。`open()` 在 Closing 时快速返回 false（不阻塞），但 `close()` 的
  第二个调用者会一直等。
- 历史：`ae0281c6`（第四轮审计修复）引入 `CloseGate`；`5505f72f` 改写
  `ClosePhase`/process-exit 路径；`0c123d24` 起宿主在 shutdown 调用。
- 归属：**D**。与 HOST-03 同一契约域；test 的 `close/open` 轮次只能把等待当
  no-return，不能把 5 秒 stop 当成能中断它。

### [HOST-05] `NetworkMountRegistry` 状态锁

- 位置：`windows/rust-cli/src/cli/host/mount.rs::NetworkMountRegistry`
- 等待形态：`Mutex<NetworkMountState>`
- 下游：reaper、shell 主线程、网络回调（`mark_session_for_cleanup` /
  `mark_session_data_changed` / `mark_connection_for_cleanup`）
- 上游：所有持锁者都只做内存表操作；`close_sessions` / `renegotiate_compact` /
  `clear` 都先克隆再放锁
- 上游是否干净：**是**。没有持锁调用 session close / network open 的路径；
  回调只做表标记；诊断快照用 `try_lock`。
- 当前兜底：无需超时；`try_diagnostic_snapshot` 已是非阻塞。
- 历史：`0c123d24` 定型；`04de8a90`（2026-12-02）补 pending data-changed session；
  `9421557b`（2026-11-13）加入 renegotiate。
- 归属：**A**。建议只在 debug 下加锁持有时间/阶段探针，便于区分“卡在注册表”
  还是“卡在会话调用”。

### [HOST-06] `DiskCapture` 的锁内同步文件写入

- 位置：`windows/rust-cli/src/cli/host/capture.rs::DiskCapture::record` /
  `stop` / `status` / `start`
- 等待形态：`Mutex<Option<CaptureState>>` + 同步 `Write::write_all` / `flush`
- 下游：所有经过 `TracingMedia` 的媒体读/写线程；`debug capture stop`；
  `CliHost::shutdown`（持 `CliHost` 锁）
- 上游：文件系统 / `BufWriter`。`record` 在锁内写 1MiB 缓冲，缓冲满时同步落盘；
  `stop` 在锁内 `flush`
- 上游是否干净：**否（外部）**。文件系统卡住时写/刷都不会返回；这是捕获功能的
  显式取舍，但会反向阻塞媒体线程和退出。
- 当前兜底：无超时；写失败会把 `active` 置 false 并保留错误文本。
- 历史：`ad080beb`（2026-11-26）加入 `.ydcap` 捕获；`04de8a90`（2026-12-02）
  收敛缓存优化时保留同步写模型。
- 归属：**C**。记录进契约：捕获开启时媒体线程可能被文件 I/O 拖住；退出先停捕获
  也可能等一次 flush。若要让退出严格有界，改为独立写线程 + 有界队列丢弃。

### [HOST-07] WinAPI sidecar provider 的 Mutex 与 DLL 加载

- 位置：`windows/rust-cli/src/diagnostics/provider.rs::WinApiSidecarProvider`
- 等待形态：`Mutex<Option<Arc<WinApiObserver>>>`；`load()` 持锁调用
  `WinApiObserver::load`
- 下游：YDDR provider `start/stop/shutdown`；`diag status` 的
  `native_status()`；`test status` 里的 `diagnostics::summary()`
- 上游：sidecar DLL 的 `LoadLibrary` / observer 初始化；`stop/shutdown` 只克隆
  `Arc` 后在锁外调用
- 上游是否干净：**否（外部）**。DLL 加载/初始化没有超时；如果 `diag status`
  与 `diag start` 在宿主侧并发，status 会卡在 observer 锁上。YDDR 的 transition
  gate 串行 start/stop，但 status 不走 gate。
- 当前兜底：无。缺失 DLL 时 `availability()` 返回 Unavailable；损坏 DLL 在
  `start` 时显式失败。
- 历史：`ded51004`（2026-08-04）引入 lazy sidecar；`291ae355`（2026-08-12）只给
  tauri 加了 60 秒和嵌入 DLL；rust-cli 的 60 秒是 2026-12-05 工作树新增（未提交），
  `windows/rust-cli/build.rs` 也是未跟踪文件。
- 归属：**C**。DLL 加载应放在可观察的启动阶段；`native_status` 不应在
  provider start 可能持锁时被同步查询。可改为 `try_lock` 返回 `unavailable`。

### [HOST-08] rust-cli 协议监听线程的 `Drop` join

- 位置：`windows/rust-cli/src/startup/single_instance.rs::ActivationListener::drop`
- 等待形态：`JoinHandle::join()`
- 下游：`run_primary_instance` 退出线程（shell 结束后 `drop(listener)`）
- 上游：`rust-cli-protocol-listener` 线程；drop 里置 `stop_requested` 后
  `poke_pipe_listener()`，再 join
- 上游是否干净：**否**。poke 只对“线程正阻塞在 `ConnectNamedPipe`”有效，而且
  `poke_pipe_listener()` 的错误被 `let _ =` 吞掉。若线程正在 `ReadFile`（客户端
  连着但不发完/不关闭），或正在 `handle_protocol_activation` 的 HTTP 请求里，
  poke 不能让它前进；join 无上限。
- 当前兜底：`connect_to_primary_pipe` 有 5 秒连接预算，但 join 没有预算。
- 历史：`582652bc`（2026-06-19）引入 rust-cli 协议启动链时同时引入 drop/poke/join；
  没有后续 deadline 修复。
- 归属：**B**。需要可取消的管道 I/O（overlapped + `CancelIoEx` 或由 drop 关闭
  监听句柄），或 drop 改为有界等待并显式泄漏线程。

### [HOST-09] rust-cli 监听线程里的阻塞 `ConnectNamedPipe` / `ReadFile`

- 位置：`windows/rust-cli/src/startup/single_instance.rs::activation_listener_loop` /
  `connect_pipe_client` / `read_pipe_message`
- 等待形态：WinAPI 同步 I/O（无 OVERLAPPED、`PIPE_WAIT`）
- 下游：监听线程自身；最终是 HOST-08 的 join
- 上游：外部命名管道客户端（第二个实例，或任何能打开该管道的进程）
- 上游是否干净：**否（外部）**。`ConnectNamedPipe` 等客户端连接，`ReadFile`
  等客户端写完/断开，都没有超时；监听线程不能自行退出，只能靠外部动作。
- 当前兜底：无。`stop_requested` 只在每轮循环顶部检查。
- 历史：`582652bc`。
- 归属：**C**（线程自身是 D 型常驻，但因有 HOST-08 的 join 才变成宿主退出风险）。
  记录：这是外部输入等待；要让加入口有界，必须改成可取消 I/O。

### [HOST-10] 第二实例的管道连接与写入

- 位置：`windows/rust-cli/src/startup/single_instance.rs::forward_protocol_uri` /
  `connect_to_primary_pipe`
- 等待形态：WinAPI `CreateFileW` 重试 + `WriteFile`
- 下游：第二实例进程启动线程（在成为主实例之前）
- 上游：主实例的监听管道
- 上游是否干净：**条件性**。`CreateFileW` 有 5 秒 deadline（50ms 重试）；
  `WriteFile` 是同步写，若主实例不读且管道缓冲满，没有超时。
- 当前兜底：连接 5 秒；写入无。
- 历史：`582652bc`。
- 归属：**C**。协议 URI 很短、64KiB 缓冲，实际风险低；仍应在契约里写明
  `WriteFile` 无超时。

### [HOST-11] 协议 entry 的阻塞 HTTP 请求

- 位置：`windows/rust-cli/src/startup/protocol.rs::fetch_entry_preview`；
  `windows/tauri-client/src-tauri/src/browser_import_preview/prepare.rs::fetch_entry_preview`
- 等待形态：`reqwest::blocking` 同步 HTTP
- 下游：rust-cli 是主启动线程或协议监听线程；tauri 是 detached 的 activation /
  prepare 线程
- 上游：外部 HTTP 服务
- 上游是否干净：**否（外部）**。代码没有显式 `.timeout(...)`；依赖 reqwest 0.12
  blocking 的默认 30 秒总 timeout。DNS/连接/读都在这个隐式预算里。
- 当前兜底：隐式 30 秒（依赖默认值，不是本仓库契约）。
- 历史：rust-cli `582652bc`；tauri `11727db2`（2026-06-19）；`291ae355` 只改了
  诊断状态事件，没有动 HTTP 超时。
- 归属：**C**。把 30 秒写成显式常量并在错误文本里带出；rust-cli 不要在主线程
  做这个请求。

### [HOST-12] shell 的 stdin/stdout 同步控制台 I/O

- 位置：`windows/rust-cli/src/cli/shell/mod.rs::run_command_loop`（`stdin.read_line`、
  `stdout.flush`）；各处的 `println!/eprintln!`（test worker、watchdog、reaper）
- 等待形态：同步控制台/管道 I/O（可视为背压）
- 下游：shell 主线程、test worker、watchdog、reaper
- 上游：用户输入 / 标准输出消费者
- 上游是否干净：**否（外部）**。`read_line` 等用户；stdout 管道不排空时
  `println!` 可以阻塞；test worker 的 fatal dump 和 watchdog 的 status 都可能
  卡在输出上。
- 当前兜底：EOF 退出；无输出超时。
- 历史：`0c123d24` 起 shell 主循环；test 输出是 2026-12-05 工作树新增。
- 归属：**C**。VM 测试必须保证 stdout/stderr 被持续消费，否则 stall 诊断本身
  会成为新的卡点。

### [HOST-13] rust-cli `nc` 在 `CliHost` 锁内做无界重协商

- 位置：`windows/rust-cli/src/cli/shell/mod.rs::execute_command`（`"nc"`）→
  `cli/host/mod.rs::renegotiate_network_compression` →
  `cli/host/mount.rs::renegotiate_compact`
- 等待形态：`Mutex`（宿主锁）+ network session `wait_for_binding`（Condvar）
- 下游：shell 主线程；reaper 线程（等 HOST-01）；退出路径
- 上游：`DiskSession::renegotiate_compact`。它先 `current_binding()`：静态会话快速
  返回；Auto 会话走 `ReconnectableSession::wait_for_binding`，只等 binding /
  closing / terminal_error
- 上游是否干净：**否**。`wait_for_binding` 没有超时；`is_exiting` 不参与判断；
  重协商本身也不检查会话是否处于 reconnecting。
- 当前兜底：无。renegotiate 内部的 pause/renegotiate/resume 控制帧各有 5 秒
  预算，但拿 binding 之前的等待不在这个预算内。
- 历史：`9421557b`（2026-11-13）引入宿主压缩重协商；`7082e865` 后续把 tauri
  的 profile 收敛接上；rust-cli 侧一直没改。
- 归属：**B**（条件环 RING-2）。先在不持 `CliHost` 锁的情况下重协商；会话
  reconnecting 时直接返回“稍后再试”，不要在命令线程等 binding。

### [HOST-14] YDDR 生命周期等待（start/stop/status/shutdown）

- 位置：`windows/rust-cli/src/diagnostics/mod.rs::start/stop/shutdown`；
  `windows/tauri-client/src-tauri/src/diagnostics/mod.rs::start/stop/shutdown`
- 等待形态：YDDR `TransitionGate`（`Mutex` + `Condvar::wait_timeout(deadline)`）、
  session drain、provider stop、collector exit
- 下游：rust-cli shell 主线程 / `run_shell` 退出；tauri async command 的
  `spawn_blocking` 任务 / `RunEvent::Exit`
- 上游：YDDR manager。`start/stop/shutdown` 各自用 `lifecycle_timeout` 取
  transition，并把同一 deadline 传给 provider/collector
- 上游是否干净：**是（宿主可见范围内）**。YDDR 的 transition gate、session drain、
  provider stop、collector exit 都有 deadline；到期返回 `TransitionTimedOut` /
  failure，不把宿主无限挂住。唯一需要注意的是 YD-1：collector 内部
  `SnapshotWorker::shutdown` 的 join 没有 deadline，超时后 worker 泄漏、session
  停在未完成，但 manager 仍能在 deadline 返回。
- 当前兜底：60 秒 lifecycle deadline（`291ae355` 给 tauri，2026-12-05 工作树给
  rust-cli）。但 `stop_with_cleanup_retry` 在 `cleanup_required()` 时会再跑一次
  `stop()`，最坏 2×60 秒；`shutdown()` 在失败时还会给 provider shutdown 另算
  同一 deadline 内的剩余时间。
- 历史：`ded51004`（rust-cli 首次接入）、`6b4af3e7`/`795b7b8f`（tauri 接入）、
  `dad20d0c`（改 `stop_with_cleanup_retry`）、`291ae355`（tauri 加 60 秒）。
  rust-cli 的 60 秒与 `build.rs` 是 2026-12-05 工作树新增，尚未提交；因此
  [vm-test-commands](./2026-12-05-vm-test-commands.md) §9 的“rust-cli 仍使用
  默认 5 秒”在提交前仍是历史描述，提交后才失效。
- 归属：**A**（上游有 deadline）。补预算：在 `diag status` / `test status` 里
  明确显示“本次 stop 是第几次 retry、已用时间、deadline”；不要只写 60 秒。

### [HOST-15] `NetworkMedia` 释放时的 cache 排空

- 位置：`windows/rust-cli/src/cli/host/disk.rs::remove_disk` / `remove_all_disks_for_shutdown`
  的 `drop(media)`；tauri 的 `runtime_flow` / `cleanup` 同样 `drop(media)`
- 等待形态：`Drop for NetworkMedia` 内 `drain_for_release(NETWORK_QUIESCE_TIMEOUT)`
  （cache flush + adopted 队列轮询），以及内层 `drop(cache)`
- 下游：host 的删盘/退出路径（rust-cli 持 `CliHost` 锁；tauri 持 `disk_catalog` 锁）
- 上游：远端网络 + cache worker。`drain_for_release` 有 deadline，拿不到
  `SyncGate` 就按失败返回；内层 Drop 在会话不可用时先 close，避免 worker 永久等待
- 上游是否干净：**条件性**。外层有 5 秒 `NETWORK_QUIESCE_TIMEOUT`，属于本地 C；
  但 `cache` 自身的 Drop 和 BackendRust 的 `AkRemoveDisk` 仍可能叠加无界等待
  （见 HOST-03）。
- 当前兜底：5 秒（cache 常量）；失败只打印 warning，不向上返回。
- 历史：`e9d35c24`（2026-06-01）cache 接入；`01d56f4a`（2026-08-30）bound
  rust-cli reconnect shutdown；`5505f72f` 统一 Discard。
- 归属：**C**。5 秒是本地外部 I/O 预算；把它写进退出契约，避免把它误当成
  `AkRemoveDisk` 的上限。

### [HOST-16] `TestManager.active` 锁

- 位置：`windows/rust-cli/src/cli/test/mod.rs::TestManager::{start,stop,status,owns_backend}`
- 等待形态：`Mutex<Option<Arc<TestRun>>>`
- 下游：shell 主线程（test start/stop/status、普通命令拒绝判断）
- 上游：持锁者只做 `Arc` 克隆、状态检查、`spawn`/`take handles`，不调用后端
- 上游是否干净：**是**。临界区短；worker 线程从不拿这把锁（只拿 `TestRun`
  的原子量和内部锁）。
- 当前兜底：无；poison 用 `into_inner` 兜底。
- 历史：2026-12-05 工作树新增（`src/cli/test/` 整个目录未跟踪）；没有历史 commit。
- 归属：**A**。debug 下可加“持锁超过 N ms 打印一次”的探针，成本低。

### [HOST-17] `tests.shutdown()` 5 秒后继续拆 Backend

- 位置：`windows/rust-cli/src/cli/shell/mod.rs::run_shell` →
  `cli/test/mod.rs::TestManager::shutdown` → `stop`
- 等待形态：轮询 `threads_alive()` 10ms × 最多 5 秒；超时后直接返回
- 下游：`run_shell` 退出线程；随后 `diagnostics::shutdown()` 和
  `host.lock().shutdown()`
- 上游：test worker 线程。它们检查 `is_stop`，但一次后端调用
  （`try_create` / `remove` / `close` / `open`）内部没有 stop 检查
- 上游是否干净：**否**。5 秒到点时 `stop()` 返回 `Ok(())`，`shutdown()` 不报错，
  主线程继续销毁 Backend；仍存活的 test 线程持有同一个 `Arc<BackendContext>`，
  会在已拆除的 session 上调 API。这不是“等待环”，是**生命周期契约违约**。
- 当前兜底：只有 5 秒报告（`test_stop state=timed_out`），但调用方没有把它当成
  不可继续的信号。
- 历史：2026-12-05 工作树新增；文档
  [vm-test-commands](./2026-12-05-vm-test-commands.md) §10 已明确“超时报告并保留
  线程，不强制退出”，但代码没有阻止后续 teardown。
- 归属：**B**。`shutdown` 必须要么等到全部线程 join，要么把“未收干净”升级为
  不拆 Backend（或直接进程退出，不跑 teardown）。

### [HOST-18] `TestManager::stop` 的 handle join

- 位置：`windows/rust-cli/src/cli/test/mod.rs::TestManager::stop`
- 等待形态：`JoinHandle::join()`（在 `threads_alive()==0` 之后逐个 join）
- 下游：shell 主线程（`test stop` 命令、退出时的 `shutdown`）
- 上游：worker 和 watchdog 线程。worker 的 `AliveGuard` 在 body 返回/panic 时
  递减 `threads_alive`；`threads_alive==0` 只说明 body 已结束，不代表 handle
  已经可 join（但通常很快）
- 上游是否干净：**条件性**。正常路径有限；但 watchdog 线程不计入
  `threads_alive`，它可能还卡在 `print_status` 的后端快照里（HOST-20），
  此时 `join` 无界。test 线程在 `remove_with_retry` 里也可能已经结束 body 之外
  的工作？body 结束即 guard drop，所以真正风险是 watchdog。
- 当前兜底：5 秒轮询只覆盖 worker 存活，不覆盖 join；join 本身没有 deadline。
- 历史：2026-12-05 工作树新增。
- 归属：**B**。join 前先确认 watchdog 也已退出，或给 join 加 debug 预算并把
  泄漏线程显式记录。

### [HOST-19] `TestRun.errors` / `TestRun.handles` 锁

- 位置：`windows/rust-cli/src/cli/test/mod.rs::TestRun::note_error/set_fatal/has_fatal`、
  `spawn_tracked` / `spawn_watchdog` / `TestManager::stop`
- 等待形态：两个 `Mutex`（错误文本、join handle 列表）
- 下游：worker（报错/panic）、watchdog、shell 主线程
- 上游：持锁者只做字符串赋值 / `Vec::push` / `Vec::take`，不调用后端
- 上游是否干净：**是**。`print_status` 也先释放 `errors` 锁再做后端快照，
  没有“持错误锁等后端”的路径。
- 当前兜底：poison 用 `into_inner`；无超时。
- 历史：2026-12-05 工作树新增。
- 归属：**A**。无预算需求；debug 探针可选。

### [HOST-20] test watchdog 的巡检与 `print_status`

- 位置：`windows/rust-cli/src/cli/test/mod.rs::watchdog_loop` / `print_status`
- 等待形态：`thread::sleep(WATCHDOG_INTERVAL=500ms)` + 同步后端快照
  `run.context.snapshot_managed_disks()` / `diagnostic_handle().try_snapshot()` /
  `try_worst_disk_wait_state()` / `crate::diagnostics::summary()`
- 下游：watchdog 自身；最终是 `TestManager::stop` 的 join（HOST-18）
- 上游：定时器 + BackendRust。定时等待一定能醒；但 `snapshot_managed_disks`
  和 `summary()` 可能被后端锁或 sidecar observer 锁挡住
- 上游是否干净：**条件性**。代码已经用 `try_snapshot` / `try_worst...`，但
  `snapshot_managed_disks()` 和 `diagnostics::summary()` 不是 try 版本。注释也
  承认“snapshot query may block behind the very teardown that caused the stall”。
- 当前兜底：500ms 巡检 + `stall_ms`（默认 5000）只报一次；`abort_on_stall`
  会把 `is_stop` 置位，但不能中断正在执行的 `print_status`。
- 历史：2026-12-05 工作树新增；[vm-test-commands](./2026-12-05-vm-test-commands.md)
  §6 已写 500ms/5000ms 口径。
- 归属：**B**。把 watchdog 的现场采集改成完全非阻塞（`try_lock` / 原子快照），
  或把 `print_status` 放到一个 detached 线程里，watchdog 自己只负责发出一次。

### [HOST-21] `StartGate` 的 Condvar 等待

- 位置：`windows/rust-cli/src/cli/test/mod.rs::StartGate::mark_ready_and_wait` /
  `abort`
- 等待形态：`Mutex` + `Condvar::wait`（**无 timeout**）
- 下游：create-race / remove-race 的每轮参与线程
- 上游：外层 test 线程负责把 `target` 个参与线程都 spawn 出来；任一 spawn
  失败会 `gate.abort()` 并 `notify_all`
- 上游是否干净：**条件性**。正常路径有限：外层线程不检查 stop，但一轮内一定
  会尝试 spawn 全部 `threads`，失败就 abort。若某个参与线程在
  `mark_ready_and_wait` 之前 panic（当前 body 第一句就是它，实际不可达），
  或未来在它之前插入可能 panic 的代码，其余线程会永久等待；`test stop`
  无法中止 gate。
- 当前兜底：只有 watchdog 的“无进展”报告；没有 gate 级 deadline。
- 历史：2026-12-05 工作树新增；注释明确“Unlike a fixed Barrier, a spawn failure
  can abort the gate”，但没有考虑 stop。
- 归属：**B**（稳健性）。改成 `wait_timeout` + stop-aware abort；debug 预算内
  释放参与者，release 仍可由构造保证。

### [HOST-22] test 每次 create/remove 调用的上游等待

- 位置：`windows/rust-cli/src/cli/test/mod.rs::create_with_retry` /
  `remove_with_retry` / `create_once` / `reopen_after_close`
- 等待形态：同步 BackendRust 调用（`try_create_managed_disk` /
  `cold_eject_managed_disk_with_media` / `remove_managed_disk_with_media` /
  `context.open`）
- 下游：test worker 线程
- 上游：BackendRust / AppKernel。create 会等 `create_gate`（close 持有时可等
  close 完成）；remove 按 SDK 契约无限等待媒体拷贝/直写归还；open 在 Closing
  时快速返回 false，但 `AkOpen` 本身同步
- 上游是否干净：**否，remove 是 no-return**。retry 循环只在两次调用之间检查
  `is_stop`，单次调用内部不可中断。
- 当前兜底：watchdog（HOST-20）只能观察无进展；`test stop` 5 秒后放弃。
- 历史：2026-12-05 工作树新增；BackendRust 契约见
  [BackendRust-SDK文档](../../windows/BackendRust/BackendRust-SDK文档.md) §7.1。
- 归属：**D**。测试线程必须接受“单次调用可能不返回”；stop 只是请求，不是
  中断。要在文档和命令输出里写清楚，不能把 5 秒当成保证。

### [HOST-23] hold 清理在 stop 后仍无限重试

- 位置：`windows/rust-cli/src/cli/test/mod.rs::run_hold` 的收尾
  `remove_with_retry(..., respect_stop=false)`
- 等待形态：无限循环 + `thread::sleep(1..10ms)` 退避（单次 remove 仍可能
  no-return）
- 下游：`test-hold` 线程；`TestManager::stop` 的 5 秒等待
- 上游：BackendRust remove 的可重试分类（`DiskCreating` / `DiskHandleNotReady` /
  `DEVICE_BUSY`）
- 上游是否干净：**否**。只要上游持续返回可重试错误，这个循环永远不退出；
  `is_stop` 被有意忽略，以保证 stop 后仍释放盘。
- 当前兜底：无。`test stop` 超时后保留线程（HOST-17）。
- 历史：2026-12-05 工作树新增；注释明确“hold cleanup disables that so disks are
  still released after stop”。
- 归属：**B**。改成“有界清理 + 显式未收干净报告”，或者把它定义为 D 型
  no-return 并禁止退出 teardown。

### [HOST-24] create-race / remove-race 的每轮 join

- 位置：`windows/rust-cli/src/cli/test/mod.rs::run_create_race` /
  `run_remove_race`
- 等待形态：`JoinHandle::join()`（每轮对全部参与线程）
- 下游：外层 test 线程（它自己计入 `threads_alive`）
- 上游：参与线程的 `create_once` / `remove_with_retry`。它们先过
  `StartGate`，再调用 BackendRust
- 上游是否干净：**否**。单次 create/remove 可能 no-return（HOST-22）；
  外层 join 无超时；`test stop` 只能等。
- 当前兜底：watchdog 观察；无 join 预算。
- 历史：2026-12-05 工作树新增。
- 归属：**D**。与 HOST-22 同域；写入测试契约。

### [HOST-25] `reopen_after_close` 的 10 秒重试与 close/open

- 位置：`windows/rust-cli/src/cli/test/mod.rs::reopen_after_close` /
  `run_session_close_rounds` / `run_close_remove_lifecycle`
- 等待形态：轮询 `context.open()`（10 秒 deadline，退避 1..10ms）；`close()` 是
  CloseGate 等待
- 下游：session-close / close-remove 测试线程
- 上游：BackendRust `open()` / `close()`。`open()` 在 Closing 时立即 false；
  `close()` 可能作为第二个调用者等 owner
- 上游是否干净：**条件性**。10 秒上限只覆盖“反复 open 失败”；一次 `close()`
  调用本身没有宿主上限，可能卡在 HOST-04 的 Condvar。
- 当前兜底：10 秒 open 重试；close 无。
- 历史：2026-12-05 工作树新增。
- 归属：**D**（close 部分）。把 10 秒当成 open 的预算，不要误认为整个会话
  关闭也有 10 秒。

### [HOST-26] tauri `DiskCatalogState` 锁跨越拆除、保存与挂载

- 位置：`windows/tauri-client/src-tauri/src/commands/disk/{create,deletion,runtime,update}.rs`；
  `workflow/{runtime_disk,network_draft,network_recovery}.rs`；
  `state/client_state.rs::ClientState`
- 等待形态：`Mutex<DiskCatalogState>`
- 下游：所有 Tauri 磁盘命令（IPC 线程）、runtime event watcher、network recovery
  worker、`RunEvent::Exit` 的前置检查（tray exit）
- 上游：当前持锁命令。典型临界区包含：
  - `cold_eject_managed_disk_with_media`（删除/拔出/失效清理）→ no-return；
  - `commit_deleted_disk` 里的 `session.close`（close notice 最多 1 秒）；
  - `save_client_state` → `CLIENT_CONFIG_LOCK` + 文件写；
  - `mount_network_disk` → `renegotiate_compact` → `wait_for_binding`；
  - `create_new_file_disk` → 文件创建/`set_len`；
  - `probe_raw_file_media` → 打开 RAW 文件；
  - `runtime_disk::mount_disk` → `AkCreateDisk`（等 `create_gate`）
- 上游是否干净：**混合，整体否**。内存操作快；拆除是 no-return；保存是外部
  文件 I/O；网络重协商可无界等 binding。只要持锁者卡住，所有磁盘命令永久等锁。
- 当前兜底：没有锁超时；debug 构建没有持锁阶段输出。YDDR 的
  `appkernel-disk-wait` probe 能观察 AppKernel 阶段，但不打断锁。
- 历史：`cfd0171ef`（2026-06-01）创建路径定下“锁内建 runtime + 保存”；
  `912ed019`/`6f139f17` 删除流程与 config 锁；`5505f72f` 统一 Discard；
  `7082e865` 把网络重协商接进 mount/update。第五轮审计的
  “tauri 退出先关网络”条目只讨论了退出，没有讨论磁盘命令的锁范围。
- 归属：**B**（其中拆除部分是 D）。先按操作拆锁：内存改动在锁内，后端拆除、
  文件保存、网络 I/O 在锁外；至少让 runtime watcher 不因一次系统弹出把
  所有命令锁死。

### [HOST-27] tauri `NetworkClientState` 锁跨越重协商（RING-1）

- 位置：`windows/tauri-client/src-tauri/src/commands/disk/update.rs::update_disk`；
  `network/session_ops.rs::renegotiate_compact_profile`；
  `state/client_state.rs::shutdown_network`
- 等待形态：`Mutex<NetworkClientState>` + `ReconnectableSession::wait_for_binding`
  （Condvar，无 timeout）
- 下游：`update_disk` 命令线程；退出线程；所有后续 `network_client` 使用者
- 上游：`DiskSession::current_binding()`。Auto 会话等 binding；只有
  closing / terminal_error / 新 binding 能推进
- 上游是否干净：**否**。`update_disk` 没有先检查 `is_reconnecting`，也没有用
  `wait_for_current_binding(timeout)`；`shutdown_network` 又被同一把锁挡住。
- 当前兜底：无。renegotiate 内部每个控制帧 5 秒，但拿 binding 不在预算内；退出
  的 60 秒诊断 deadline 也覆盖不到这里。
- 历史：`9aa9d744`（2026-06-11）在 `update_disk` 里持 `network_client` 查 session；
  `7082e865`（2026-11-13）把 `renegotiate_compact_profile` 放进同一锁内；
  `4039f654`（2026-08-30）只把 `close_all()` 移出锁，没有把重协商移出锁。
- 归属：**B**。RING-1 的根因；见 4.1 第 1 条。

### [HOST-28] `CLIENT_CONFIG_LOCK` 的读写锁与文件 I/O

- 位置：`windows/tauri-client/src-tauri/src/state/client_config.rs`
- 等待形态：进程级 `RwLock<()>`；`update_client_config` 在写锁内做
  load-modify-save（`fs::read_to_string` / `fs::write`）
- 下游：所有 `load_client_config` / `save_client_state` / `save_client_theme`
  的调用方；多数 tauri 命令在持 `disk_catalog` 时调用 `save_client_state`
- 上游：文件系统
- 上游是否干净：**否（外部）**。文件系统卡住时写锁持有者不返回；等待读/写锁
  的命令全部阻塞。
- 当前兜底：无超时。注释明确“update 的回调不能再调用本模块，否则死锁”；这是
  一个已经写下的 no-reentrancy 约束，不是运行时保护。
- 历史：`6f139f17`（2026-12-03，第三轮审计修复）引入进程级锁，目的是让
  theme/disk 并发更新合并而不是互相覆盖。
- 归属：**C**。写进契约：配置文件所在卷必须可用；GUI 的“保存失败”提示要能在
  文件 I/O 卡住时仍然可见（目前做不到，因为命令线程被锁住）。

### [HOST-29] tauri 网络恢复协调器的 Condvar 与 `thread::scope` join

- 位置：`windows/tauri-client/src-tauri/src/state/client_state.rs::NetworkRecoveryCoordinator`；
  `workflow/network_recovery.rs::run_worker` / `recover_endpoint_group`
- 等待形态：`Condvar::wait_timeout(5s/1s)` + `thread::scope` 对每个 endpoint
  worker 的 `join()`
- 下游：`yumedisk-network-recovery` worker 线程（detached，进程退出不 join）
- 上游：定时器 + endpoint worker。worker 里做 `open_session`（bootstrap 与各控制帧
  各有 5 秒预算）、`runtime_disk::mount_disk`（持 `disk_catalog`，可能等
  `AkCreateDisk`）、`save_client_state`（文件 I/O）
- 上游是否干净：**条件性**。Condvar 有 timeout，且用 revision 避免丢唤醒；
  `thread::scope` 的 join 没有 deadline，如果某个 endpoint worker 卡在
  `disk_catalog` 或后端 create，scope 永远不返回。
- 当前兜底：Condvar 5/1 秒；scope join 无。退出只置 `is_exiting`，不 join
  worker，所以进程可以走，但 worker 可能仍持锁。
- 历史：`ee0f6813`（2026-09-05）重构网络盘无效恢复模型，引入 coordinator；
  之前是更简单的 pending recovery 队列。
- 归属：**B**（scope join 部分）。给每个 group 一个 deadline；或者不 join，
  改为 detached 并在 `is_exiting` 后只允许关闭自己的临时 session。

### [HOST-30] tauri runtime event watcher 线程

- 位置：`windows/tauri-client/src-tauri/src/lib.rs::spawn_runtime_event_watcher`
- 等待形态：`thread::sleep(100ms)`；无 join
- 下游：watcher 自身；与所有磁盘命令竞争 `disk_catalog`
- 上游：定时器 + `is_exiting`
- 上游是否干净：**是**。每 100ms 必醒；`is_exiting` 后 break。它不 join，
  所以退出不会被它挡住。
- 当前兜底：100ms 轮询；没有退出 join/latch（但它会看到 `is_exiting`）。
- 历史：`651a6b80`（2026-05-31）引入；`abe40c74`（2026-06-11）加 cache busy
  比较；`05b1be0f` 加重连集合。
- 归属：**A**。补预算：给一次 tick 的持锁/保存耗时加 debug 探针；退出时若要
  保证它不再持 `disk_catalog`，需要一个 join 或 epoch 检查。

### [HOST-31] `BrowserImportPreviewState` 锁

- 位置：`windows/tauri-client/src-tauri/src/state/client_state.rs` 的
  `browser_import_preview`；`browser_import_preview/{presentation,prepare,dismiss,confirm}.rs`
- 等待形态：`Mutex<BrowserImportPreviewState>`
- 下游：preview command、prepare worker、protocol activation worker、
  runtime/main-window ready 事件
- 上游：持锁者只做状态迁移、克隆 session/快照；不调用 network/backend
- 上游是否干净：**是**。所有会话清理、open、disk catalog 操作都在放锁之后。
- 当前兜底：无；poison 直接 expect（会 panic 而不是静默）。
- 历史：`11727db2`（2026-06-19）引入 preview；后续拆分文件；`291ae355` 增加
  诊断状态事件，未改锁边界。
- 归属：**A**。无预算需求；可在 debug 下记录持锁时间。

### [HOST-32] tauri preview / protocol worker 线程

- 位置：`browser_import_preview/prepare.rs::spawn_prepare_task`；
  `browser_import_preview/protocol.rs::handle_protocol_activation`
- 等待形态：detached `thread::spawn`；线程内 HTTP（隐式 30 秒）+ network
  `open_session`（bootstrap 5 秒）+ `run_on_main_thread`（不等待）
- 下游：无本地 join；只有线程自身
- 上游：外部 HTTP / gateway、`DiskCatalogState`、`NetworkClientState`
- 上游是否干净：**条件性**。HTTP 有隐式 30 秒；open 有 5 秒；但线程可能在
  `disk_catalog` 锁上无界等待（HOST-26）。
- 当前兜底：外部 I/O 的隐式预算；没有线程级 deadline/join。
- 历史：`11727db2`；`291ae355` 把诊断 start/stop 放进 protocol activation 线程。
- 归属：**C**。线程是 detached，进程退出可回收；记录“它可能长时间占着 catalog
  锁”的风险，并在 prepare 路径避免持锁做网络。

### [HOST-33] tauri 单实例唤醒监听 `WaitForSingleObject(INFINITE)`

- 位置：`windows/tauri-client/src-tauri/src/single_instance.rs::spawn_wake_listener`
- 等待形态：WinAPI 事件等待，`INFINITE`
- 下游：detached 唤醒线程；无 join
- 上游：第二个实例 `SetEvent`，或进程退出
- 上游是否干净：**否（外部）**。没有第二实例时永远等待；这是设计。
- 当前兜底：无；进程退出由 OS 终止线程。
- 历史：`11727db2`（2026-06-19）引入 tauri 单实例与协议监听。
- 归属：**C**（线程自身是 D 型常驻）。写进契约：该线程不参与退出 join。

### [HOST-34] tauri 协议监听线程的阻塞管道 I/O

- 位置：`windows/tauri-client/src-tauri/src/single_instance.rs::activation_listener_loop`
  / `connect_pipe_client` / `read_pipe_message`
- 等待形态：同步 `ConnectNamedPipe` / `ReadFile`（`PIPE_WAIT`，无超时）
- 下游：detached 协议监听线程；无 join
- 上游：外部管道客户端；同一线程还会同步执行
  `handle_protocol_activation`（含 HTTP、诊断 start/stop）
- 上游是否干净：**否（外部）**。没有停止路径；线程在进程退出前一直可阻塞。
- 当前兜底：无；没有 drop/stop 协议。
- 历史：`11727db2`；`291ae355` 在 handler 里加了 `STATUS_CHANGED_EVENT`。
- 归属：**C**。记录：tauri 的单实例监听是常驻线程；诊断 start/stop 在该线程上
  同步执行，最坏 2×60 秒，期间后续协议消息排队。

### [HOST-35] tauri 退出确认 `MessageBoxW`

- 位置：`windows/tauri-client/src-tauri/src/lib.rs::confirm_exit_while_syncing`
- 等待形态：WinAPI 模态对话框
- 下游：tray menu 事件线程（退出动作）
- 上游：用户点击
- 上游是否干净：**否（外部）**。用户不点，退出不前进；这是显式交互。
- 当前兜底：无超时（正确语义）。调用前会短暂锁 `disk_catalog` 统计
  `Syncing`；若磁盘命令持锁卡住，对话框甚至弹不出来。
- 历史：`0774f6f7`（2026-06-19 之后）加入退出确认；第五轮审计 TODO 5 把统计
  改成 `has_unflushed_writes`。
- 归属：**C**。写进契约：退出确认是 UI 等待；前置统计不应在可能被无界命令
  持有的锁上做（或先做原子快照）。

### [HOST-36] tauri 文件选择对话框

- 位置：`windows/tauri-client/src-tauri/src/backend/disk_service/create.rs::pick_raw_file_path`
  / `pick_new_raw_file_path`
- 等待形态：`rfd::FileDialog::pick_file/save_file` 模态对话框
- 下游：`pick_raw_file_path` / `pick_new_raw_file_path` Tauri 命令线程
- 上游：用户选择/取消
- 上游是否干净：**否（外部）**。用户不操作，命令不返回。
- 当前兜底：无（正确语义）；不持任何宿主锁。
- 历史：`abbe42b1`（2026-10-15，模块拆分）把对话框放进 `disk_service`；此前已在
  创建流程里。
- 归属：**C**。记录：两个命令可能在用户离开时长期占用一个 IPC 线程；不影响
  其他锁。

### [HOST-37] tauri `RunEvent::Exit` 的退出顺序与网络清空

- 位置：`windows/tauri-client/src-tauri/src/lib.rs::run` 的 `RunEvent::Exit`
- 等待形态：`ClientState::shutdown_network`（`network_client` 锁 +
  `NetworkRuntime::close_all`，每个 session close 最多 1 秒）+ 之后
  `diagnostics::shutdown`（YDDR deadline）
- 下游：Tauri 主事件循环退出线程
- 上游：网络会话、YDDR
- 上游是否干净：**混合**。`close_all` 不 join transport，每个 session close
  的 close notice 有 1 秒 `SESSION_CLOSE_FLUSH_TIMEOUT`；YDDR 有 60 秒 deadline。
  但 `shutdown_network` 先抢 `network_client` 锁，RING-1 会把它挡死。
- 当前兜底：YDDR 60 秒；网络 close 每会话 1 秒；没有“锁获取”上限。
- 历史：`c9b623b7`（2026-08-30）加入退出时 `mark_exiting + shutdown_network`；
  `4039f654` 把 `close_all` 移出锁；顺序一直是网络先、YDDR 后。YDDR 运行时
  文档 §4 把它记为产品取舍，`tauri-client/diagnostics.md` 只写“有界 shutdown”。
- 归属：**B**。两个问题：
  1. 锁获取可能被 RING-1 挡住；
  2. 目标文档要求“先停 YDDR 采最终快照，再清网络”，代码相反。要么改代码，
  要么把“最终快照不含网络现场”正式写进 tauri 诊断契约，删掉“应先停 YDDR”
  的旧目标。

### [HOST-38] tauri 诊断命令的 `spawn_blocking().await`

- 位置：`windows/tauri-client/src-tauri/src/commands/diagnostics.rs::run_control`
- 等待形态：async task 等待 blocking pool 的 `JoinHandle`（内部 oneshot）
- 下游：`start_diagnostics` / `stop_diagnostics` Tauri async command
- 上游：blocking 任务里的 YDDR `start/stop`
- 上游是否干净：**是**。YDDR 的 60 秒 deadline 保证 blocking 任务最终返回；
  async command 不会永久挂住 UI 线程（它不占主线程）。
- 当前兜底：YDDR 60 秒（`stop_with_cleanup_retry` 最坏 2×60 秒）。
- 历史：`795b7b8f`（2026-08-06）引入设置页控制面；`291ae355` 加 60 秒；
  `dad20d0c` 改 cleanup retry。
- 归属：**A**。补预算：DTO 里带 `attempts`/`elapsedMs`，让 UI 能显示“第二次
  重试”而不是只有一个 busy。

### [HOST-39] `BackendContext::drop` 的 signal 线程 join

- 位置：`windows/tauri-client/src-tauri/src/lib.rs` 进程退出时 `ClientState`
  析构 → `BackendContext::drop` → `shutdown_for_process_exit`
- 等待形态：`JoinHandle::join()`（signal 线程）；commit 线程刻意不 join
- 下游：进程退出线程（最后析构）
- 上游：`run_signal_loop`。`shutdown_for_process_exit` 置 `stop` 并 `SetEvent`；
  signal 线程在事件上醒来后退出
- 上游是否干净：**是**（设计上）。signal 线程的等待是事件驱动，SetEvent 后
  应退出；commit 线程被显式放弃，避免慢链路 I/O 卡住进程退出。
- 当前兜底：无 join 预算；release 依赖 signal 线程必然响应事件。
- 历史：`0c123d24` 起 Drop 走 `shutdown_for_process_exit`；`5505f72f` 明确
  “进程退出不调用受控 close、不 join commit 线程、进程级泄漏”。
- 归属：**A**。debug 下给 signal join 一个预算并在超时打印 stage；release 保持
  无界（但要写在契约里）。

### [HOST-40] tauri 启动期 sidecar DLL 部署与加载

- 位置：`windows/tauri-client/src-tauri/src/diagnostics/mod.rs::install` →
  `diagnostics/resource.rs::deploy` + `WinApiObserver::load/status`
- 等待形态：同步文件复制/哈希/`MoveFileExW` + `LoadLibrary` 初始化
- 下游：`run()` 启动线程（在 Tauri builder 之前）
- 上游：文件系统 + DLL 的 DllMain/初始化
- 上游是否干净：**否（外部）**。没有超时；DLL 部署或加载卡住时应用不进入事件
  循环。
- 当前兜底：无；部署失败/状态异常会显式返回错误并退出。
- 历史：`6b4af3e7`（2026-08-05）tauri 装载内嵌 YDDR；`291ae355`（2026-08-12）
  加强 build.rs 嵌入/复制；`windows/rust-cli/build.rs` 是 2026-12-05 工作树
  新增的对称实现。
- 归属：**C**。启动阶段的外部 I/O 等待；写进发布契约（sidecar 必须在本地
  可读卷上，且不能是慢速网络路径）。

## 4. 按归属分组的行动计划

### 4.1 B 类（先修上游/宿主缺陷）

1. **RING-1 / HOST-27**：把 `renegotiate_compact_profile` 移出
   `network_client` 锁；锁内只克隆 `DiskSession`。调用前先
   `try_ensure_usable()`/`is_reconnecting()` 判断，重连中直接返回
   `disk-reconnecting`。若必须等 binding，用
   `wait_for_current_binding(5s)` 而不是无界 `current_binding()`。
   同时让 `shutdown_network` 在抢锁之前就能置一个原子 `closing` 意图，或直接
   用初始化时保存的 `NetworkRuntime` clone 调 `close_all()`，避免“只有拿到锁
   才能制造 closing”的所有权环。
2. **HOST-01 / HOST-02 / HOST-13**：缩 `CliHost` 锁。网络重协商、`cold_eject`、
   `context.close`、`debug capture` 都不应在 `CliHost` 锁内。reaper 的
   `stop_dead_network_reaper` 改成有界 join，超时打印“仍持有 host 锁的线程/
   最后阶段”并保留线程，不要无界等。
3. **HOST-26**：按操作拆 `DiskCatalogState`：内存表改动在锁内，后端拆除/
   文件保存/网络 I/O 在锁外。至少把 `save_client_state` 改成“锁内取快照，
   锁外写”，让一次慢磁盘写不阻塞所有命令。`runtime event watcher` 的系统
   弹出处理也要避免在 `disk_catalog` 锁内做 `remove`。
4. **HOST-17 / HOST-18**：`TestManager::stop` 的超时必须变成调用方可见的失败；
   `TestManager::shutdown` 在超时后**不得**继续 `diagnostics::shutdown` +
   `host.shutdown`。二选一：继续等待到 join，或直接进程退出（跳过 Backend
   teardown），并把这条写进 test 契约。
5. **HOST-08 / HOST-09**：协议监听改为可取消 I/O（overlapped +
   `CancelIoEx`/关闭句柄 + 事件），drop 不要吞 `poke` 错误；HTTP 请求不要跑在
   监听线程上（或至少显式 30 秒并在 join 前 detach）。若短期不改，drop 用
   有界等待并明确“泄漏监听线程，进程随后退出”。
6. **HOST-20 / HOST-21**：watchdog 的现场采集改成完全非阻塞；`StartGate`
   改成 stop-aware 的 `wait_timeout`，`test stop` 能 abort gate。
7. **HOST-23 / HOST-29**：hold 清理与 recovery scope join 都加“有界 + 显式
   未收干净”出口；不要把无限重试藏在 `test stop` 背后。
8. **HOST-37**：在“改代码先停 YDDR”与“改文档承认网络先关”之间定一个来源。
   如果保留当前代码，删除 `docs/projects/yddr/runtime.md` §4 的“应先停 YDDR”
   目标句，改为明确的 tauri 取舍；如果改代码，则把 `diagnostics::shutdown`
   移到 `shutdown_network` 之前，并验证最终快照确实包含网络现场。

### 4.2 A 类（补预算/诊断覆盖）

1. **HOST-14 / HOST-38**：`diag status` 与 tauri DTO 增加
   `attempts`、`elapsed_ms`、`deadline_ms`，明确 `stop_with_cleanup_retry`
   最坏 2×60 秒；不要让文档只写“60 秒”。
2. **HOST-05 / HOST-16 / HOST-19 / HOST-31**：debug 下增加锁持有时间/阶段
   探针（超过阈值打印一次），release 不改变行为。这些锁的上游已干净，不需要
   超时。
3. **HOST-30**：runtime watcher 增加退出 latch/join（或 epoch 检查），保证
   `RunEvent::Exit` 后它不再持有 `disk_catalog`；debug 下记录单 tick 持锁时长。
4. **HOST-39**：debug 给 signal 线程 join 一个预算；release 保持“事件驱动必然
   退出”，并把 commit 线程的有意泄漏写进契约。
5. **HOST-14 的 sidecar 例外**：`diag status` 的 `native_status()` 改为
   `try_lock`，避免被 HOST-07 的 DLL 加载挡住（这样 HOST-07 的 C 也不会污染
   A 类诊断路径）。

### 4.3 C 类（外部依赖，记录/显式超时）

1. **HOST-11 / HOST-32**：把 reqwest 的 30 秒默认值写成显式常量，并带上
   `entry_url`/阶段到错误文本；rust-cli 的启动期请求不要在 shell 主线程做。
2. **HOST-10 / HOST-33 / HOST-34**：命名管道/事件是外部输入等待。写进契约：
   `ConnectNamedPipe`/`ReadFile`/`WaitForSingleObject` 没有超时，监听线程是
   常驻线程，不参与退出 join；`WriteFile` 无超时。
3. **HOST-06 / HOST-28**：文件系统等待（capture、client.json）没有超时；捕获
   开启时媒体线程可能被同步写拖住，GUI 保存可能被卷拖住。写进产品契约：
   慢卷/挂起卷会表现为硬挂，而不是错误返回。
4. **HOST-07 / HOST-40**：sidecar 的 DLL 部署/加载没有超时；启动期和
   `diag status` 都要能显示 `unavailable`，不要让 `native_status` 在加载中
   阻塞状态查询。
5. **HOST-35 / HOST-36**：模态 UI（退出确认、文件选择）按设计无超时；前置的
   数据快照不要放在可能被无界命令持有的锁上。
6. **HOST-15**：把 `NETWORK_QUIESCE_TIMEOUT=5s` 写进释放契约，明确它只是
   `NetworkMedia::drop` 的 cache 排空上限，不是 `AkRemoveDisk` 的上限。

### 4.4 D 类（no-return 契约）

1. **HOST-03 / HOST-04 / HOST-22 / HOST-24 / HOST-25**：统一写一条宿主契约：
   “调用 `cold_eject_managed_disk_with_media`、`remove_managed_disk_with_media`、
   `BackendContext::close`/`open` 时，release 构建可能永不返回；debug 构建的
   AppKernel 5 秒 join 预算只用于留下 wait stage/bugcheck，不用于恢复。”
   引用 [close-invariants](../../protocols/driver-app/close-invariants.md) §1/§2、
   [BackendRust-SDK文档](../../windows/BackendRust/BackendRust-SDK文档.md) §7.1、
   [AppKernel-SDK文档](../../windows/AppKernel/AppKernel-SDK文档.md) 的
   `AK_DISK_WAIT_STAGE`。
2. 在这条契约下，`test stop` 的 5 秒、`rfd`/`MessageBox` 的 UI 等待、YDDR 的
   60 秒都只是**观察/交互**预算，不得被描述成能中断 D 型等待。
3. 每个 D 型调用点在 debug 下必须能把当前阶段暴露给 `test status` / `diag status`：
   BackendRust 已有 `try_worst_disk_wait_state`；宿主应把 stage、generation、
   `workers_remaining` 打进 debug 日志（HOST-02/03/20/26）。

## 5. 交叉引用与 YDDR 侧兜底

### 5.1 与现有文档的关系

- [`docs/projects/rust-cli/README.md`](../../projects/rust-cli/README.md)
  - “诊断记录”说 `DiagnosticManagerConfig` 使用 60 秒、`build.rs` 构建 sidecar、
    退出先停 YDDR；这些在 2026-12-05 工作树里才与 rust-cli 代码对齐（60 秒和
    `build.rs` 未提交）。
  - “test 命令”说 `test stop` 等 5 秒、超时保留线程；本文件 HOST-17 指出
    后续 teardown 仍会继续，是文档没覆盖的缺口。
- [`docs/projects/rust-cli/network.md`](../../projects/rust-cli/network.md)
  - “后台同步”写明 reaper/event reconcile 是单次唤醒处理积压、诊断只允许
    有界 `try_lock`、诊断停止不持 `CliHost` 锁、退出先停 YDDR。代码在
    rust-cli 侧符合这些口径；tauri 侧不满足“先停 YDDR”（HOST-37）。
  - “client 主动关闭 logical session 只等 1 秒”是 HOST-37/HOST-15 的预算来源。
- [`docs/tmp/2026-12-05-vm-test-commands.md`](./2026-12-05-vm-test-commands.md)
  - §6 的 500ms 巡检 + 5000ms stall 对应 HOST-20；本文件补充“watchdog 自己
    可能被 `print_status` 的后端快照卡住”。
  - §9 的“rust-cli 仍使用默认 5 秒”“没有 build.rs”是历史描述；工作树已补
    60 秒与 `build.rs`，提交后要刷新该节，并把 HOST-07/HOST-14 的 sidecar
    lazy load 风险补进去。
  - §10 的 “test stop 超时后保留线程、不强制进程退出”需要再加一句：
    保留线程后不能继续拆 Backend（HOST-17）。
- [`docs/projects/tauri-client/diagnostics.md`](../../projects/tauri-client/diagnostics.md)
  - 只写“正常退出执行有界 shutdown”，没有写顺序；结合
    [`docs/projects/yddr/runtime.md`](../../projects/yddr/runtime.md) §4 的
    “tauri 先网络、后 YDDR，是当前产品取舍”，HOST-37 的文档冲突就清楚了。
- [`docs/projects/tauri-client/network.md`](../../projects/tauri-client/network.md)
  - “应用退出先标记 exiting，清空 opened/draft/pending，再 `close_all`”对应
    HOST-37；`close_all` 不 join transport，但会逐 session close（1 秒）。
- [`docs/protocols/driver-app/close-invariants.md`](../../protocols/driver-app/close-invariants.md)
  与 [`docs/protocols/driver-app/concurrency.md`](../../protocols/driver-app/concurrency.md)
  - release 无限等待、debug 5 秒 + bugcheck 是 HOST-03/04/22/24/25 的 D 类依据。
- [`docs/tmp/2026-12-06-wait-convergence-yddr.md`](./2026-12-06-wait-convergence-yddr.md)
  - YD-1（快照 worker join 无 deadline）是 HOST-14 的“60 秒只能观察、不能中断”
    的上游背景；YD-2/YD-5/YD-7 是 HOST-14 能返回的依据。

### 5.2 哪些等待的兜底在 YDDR 侧

- **HOST-14 / HOST-38**：`diag start/stop/status/shutdown` 的唯一 deadline 来自
  YDDR `DiagnosticSessionManager`；宿主没有自己的超时。YDDR 的 transition gate、
  session drain、provider stop、collector exit 必须保持有 deadline；YD-1 的
  snapshot join 超时后只能泄漏 worker，宿主仍会返回。
- **HOST-07**：sidecar 的 `stop/shutdown` 由 YDDR provider 调用，deadline 由
  YDDR 传入；但 `native_status()` 是宿主自己调的，YDDR 不兜底。
- **HOST-01 / HOST-03 / HOST-26 / HOST-27**：AppKernel 等待的可见性由 YDDR
  `appkernel-disk-wait` BudgetProbe 提供（两个宿主都注册了
  `register_appkernel_budget_probe`）。它只记录 `REMOVE_DISK_RETRY` /
  `STOP_WORKERS_JOIN` / `HOST_CALLBACK_DRAIN` / `SESSION_SWEEP` / `TEARDOWN`
  的阶段和超预算，不推进、不中断、不释放锁。
- **HOST-20**：watchdog 的 `diagnostics::summary()` 走 YDDR `status()`；YDDR
  只读 manager 状态，不参与 test 线程前进。
- **HOST-27（RING-1）**：YDDR 完全帮不上；这是宿主 `network_client` 锁与
  network-core 重连绑定的所有权问题，必须宿主修。
- **HOST-08 / HOST-09 / HOST-10 / HOST-33 / HOST-34**：命名管道/事件等待没有
  YDDR 兜底；它们发生在诊断安装前后，属于进程启动/退出基础设施。
- **HOST-11 / HOST-32**：HTTP 等待没有 YDDR 兜底；只有 reqwest 的隐式 30 秒。
- **HOST-06 / HOST-28 / HOST-40**：文件系统等待没有 YDDR 兜底；YDDR 自己的
  store 也有同类无超时 I/O（见 YD-12），两条线都只能写契约。
- **HOST-35 / HOST-36**：UI 等待没有 YDDR 兜底。

## 6. 覆盖矩阵（按等待形态）

| 等待形态 | 覆盖条目 | 说明 |
| --- | --- | --- |
| `Mutex` / `RwLock` | HOST-01、05、06、07、16、19、26、27、28、31、39 | 所有宿主业务锁已列出；锁序为 `disk_catalog → network_client → CLIENT_CONFIG_LOCK` |
| `Condvar` | HOST-04、21、29 | `CloseGate`、`StartGate`、恢复协调器 |
| `JoinHandle::join()` | HOST-02、08、18、24、29、39 | reaper、协议监听、test、recovery scope、BackendContext Drop |
| channel `recv/send` / 背压 | HOST-06、12 | 宿主两个 crate 没有显式 `mpsc`/`oneshot`/`sync_channel`；跨线程交付用 `Mutex<Vec>` / `Condvar` / 原子；同步文件写和控制台输出是事实上的背压 |
| `with_lifecycle_timeout(60s)` 覆盖 | HOST-14、38 | 只覆盖 YDDR start/stop/shutdown；不覆盖锁获取、sidecar status、socket/pipe、文件 I/O、后端拆除 |
| 退出顺序里的 join | HOST-02、08、17、18、24、37、39 | rust-cli：reaper → test → YDDR → CliHost；tauri：网络 → YDDR，Backend Drop 在最后 |
| tauri IPC / 事件 / 命令并发 | HOST-26、27、29、30、31、32、33、34、37、38 | 同步命令串行在 `disk_catalog`；诊断命令走 blocking pool；watcher/recovery/preview/listener 为独立线程 |
| `std::process` 子进程 | 无 | 两个 crate 的 `src` 都没有 `Command`/`Child::wait`；只有 `process::exit`/`process::id` |
| WinAPI | HOST-08、09、10、33、34、35 | 命名管道、事件、MessageBox；见单实例与退出确认 |
| sidecar DLL 加载 | HOST-07、40 | rust-cli lazy load；tauri 启动期部署/加载 |
| `Arc<Mutex<CliHost>>` / `Arc<BackendContext>` 边界 | HOST-01、03、04 | test 线程只克隆 `Arc<BackendContext>`，不拿 host 锁；但 `tests.shutdown` 的超时让这个边界失效（HOST-17） |
| test 线程模型 | HOST-16 ~ HOST-25 | `TestManager.active`、watchdog、StartGate、retry、hold 清理、round join、close/open |
