# VM 故障注入与 rust-cli test 命令（当前待办）

2026-12-05 起。目标：把 VM 上的并发、关闭、200 轮压测做成 rust-cli 的常驻 `test`
命令，用真实驱动栈跑，不靠外部临时脚本编排。

`test` 是 rust-cli 的常驻命令，不按 debug/release 或环境变量隐藏。rust-cli 本身就是
开发者测试终端。

## 1. 当前代码核对

- `CliHost.context` 现在是 `BackendContext`，shell 外壳是 `Arc<Mutex<CliHost>>`。测试
  线程如果每次操作都锁 host，会把并发测试串行化。需要把 `context` 改成
  `Arc<BackendContext>`，测试线程克隆 `Arc` 后直接调用，不拿 host 锁。
- `BackendContext::try_create_managed_disk` 支持 `target_id = YUMEDISK_MAX_TARGETS`
  自动选 target；选 target、存在检查、插表在 BackendRust map 锁内完成。失败会返还
  `Box<dyn Media>`，可以用同一个 media 重试。
- 建盘失败文本有两类：BackendRust 自己的错误码（`no-free-target`、
  `target-already-exists`、`session-not-open`、`invalid-*` 等）和 AppKernel 返回的
  `0xXXXXXXXX` 状态。需要按状态区分可重试与致命。
- 删除 API 已是 `Result<Option<Box<dyn Media>>, RemoveError>`：
  `RemoveError` 为 `SessionNotOpen`、`SessionClosing`、`DiskCreating`、
  `DiskHandleNotReady`、`RemoveFailed(status)`。`Ok(None)` 表示已不存在/已移除。
- `DenseMemoryMedia::new` 已由 rust-cli 使用，测试建盘可以直接用它。
- `BackendContext::close/open` 可重复调用；`close` 是 all-or-nothing，返回即所有盘
  已释放。`snapshot_managed_disks()`、`snapshot_log_lines()`、
  `BackendDiagnosticHandle::try_worst_disk_wait_state()` 可用于失败现场。
- 当前没有 `test` 命令；解析、帮助和 shell 分发都要新增。

## 2. 命令面

```text
test <subcommand> [key=value ...]
test stop
test status
test list
```

`test <subcommand>` 立即返回，后台线程开始跑；shell 继续响应 `test stop/status`。
同一时间只允许一个测试。

| 子命令 | 参数 | 行为 |
| --- | --- | --- |
| `concurrency-add-remove` | `threads`、`rounds`（0=直到 stop）、`delay_ms`、`size`、`disposition=adopt\|discard` | 每线程循环建盘→删盘；只共享 `isStop` 和计数原子量，不额外加锁 |
| `create-race` | `threads`、`target`、`rounds` | 多线程对同一 target 建盘；每轮保留一个胜者再删除 |
| `remove-race` | `threads`、`rounds`、`size` | 每轮建一块盘，多线程同时删；期望一个 `Ok(Some)` + 其余 `Ok(None)` |
| `normal-200` | `rounds`（默认 200） | 单线程建删 200 轮，记录每轮耗时 |
| `target-reuse-200` | `rounds`、`target`（默认 0） | 固定 target 连续建删 200 轮 |
| `session-close-200` | `rounds`、`size` | 建盘→`close()`→`open()`，确认盘清空、无残留 |
| `close-remove-race` | `rounds`、`size`、`threads=2` | 一个线程反复 open/close，另一个建删；`session-not-open` 在关闭窗口内算预期 |
| `hold` | `disks`、`size`、`name_prefix` | 建 N 块盘并保持，直到 `test stop`；每块用唯一 friendly name，并在 `test status` 打印 target/friendly name，供管理员脚本用 `Get-Disk` 找到 `\\.\PhysicalDriveN` |
| `pause-renegotiate` | `server`、`claim`、`rounds` | 网络盘写负载 + pause/renegotiate/resume；需要 server |
| `network-reconnect` | `server`、`claim`、`rounds` | 网络盘写 + 断线重连；需要 server |

`test status` 输出：线程/存活、建/删/`Ok(None)`/`Err` 计数、最大/最近耗时、最后错误、
距上次进展毫秒数、`stalled`、后端盘 lifecycle 分布、队列深度、
`try_worst_disk_wait_state()`、`snapshot_managed_disks()`，以及 YDDR `diag status`
摘要（如果正在跑）。

## 3. 执行器

- `CliHost.context: Arc<BackendContext>`；现有 `self.context.*` 通过 Deref 保持。
- `TestManager` 由 `run_shell` 持有，不放进 `CliHost` 业务锁；`test start` 只在克隆
  `Arc<BackendContext>` 时短暂锁 host，之后线程不再拿 host 锁。
- `TestRun` 只共享：
  - `is_stop: AtomicBool`
  - 计数/耗时原子量
  - `last_progress_tick`
  - 致命错误（只在错误路径用一次 `Mutex<Option<String>>`，这是必要锁）
  - 线程 join handles（join 在 stop 时一次性做）
- 每个测试线程用 `catch_unwind` 包住循环，panic 也按致命错误处理。
- `test stop` 置 `is_stop` 后 join，带超时；超时只报告“线程仍在”，不假装成功。
- 测试期间普通 `create/rm` 命令拒绝执行，避免抢 target；`test stop/status` 始终可用。
- **互斥规则**：`session-close-200`、`close-remove-race` 要求 backend 为空且没有网络挂载，
  否则拒绝启动（测试会关闭整个会话并清掉所有盘）；`create-race`、`target-reuse-200`
  要求指定 target 当前空闲。其他测试可以和普通盘并存，但测试运行期间普通建删命令仍拒绝。
  正常盘无法与这些独占测试并存，这是测试模型接受的限制，不做共存兼容。

## 4. 错误分类

并发循环不做任何业务锁，只保留 `is_stop`。

### 建盘

```text
while !is_stop:
    media = DenseMemoryMedia::new(size)
    loop:
        match try_create_managed_disk(auto target, media):
            Ok(target) -> break
            Err(media) with error:
                no-free-target / target-already-exists -> backoff, retry
                session-not-open / session-closing -> fatal（普通测试）
                invalid-* / media-size-mismatch -> fatal（测试配置错）
                0x80000011 (DEVICE_BUSY) -> backoff, retry
                0xC0000035 (ALREADY_EXISTS) -> backoff, retry
                other 0x... -> fatal
        if fatal: set fatal, is_stop=true, print snapshot
```

`no-free-target` 重试要带短暂退避（1–10ms），避免线程空转。`target-already-exists`
在自动选 target 时出现说明有并发窗口，也按可重试处理并计数。

### 删除

```text
loop:
    match remove_managed_disk_with_media(target) / cold_eject:
        Ok(Some(media)) -> success
        Ok(None) -> success/no-op
        Err(DiskCreating / DiskHandleNotReady) -> backoff, retry
        Err(RemoveFailed(0x80000011)) -> backoff, retry
        Err(SessionNotOpen/SessionClosing) -> fatal（普通测试）
        Err(other) -> fatal
```

`remove-race` 的 `Ok(None)` 是预期结果；其他测试的 `Ok(None)` 只记录为 no-op 计数。
`close-remove-race` 在关闭窗口内出现 `SessionNotOpen`/`SessionClosing` 算预期，不算
致命，但必须等 close 完成并重新 open 后继续。

### 致命错误现场

- 打印 `test status`、`snapshot_managed_disks`、`query_debug_snapshot`、`snapshot_log_lines`；
- 如果 YDDR 正在跑，收集当前 session 目录/`diag status`；
- 不生成进程 dump；需要进程现场时保留进程和线程，交给 debugger/YDDR/process sampler。

## 5. 200 轮压测矩阵

| 项 | 命令 | 次数 | 观测 |
| --- | --- | --- | --- |
| 正常建删 | `test normal-200 rounds=200` | 200 | 0 错误、无句柄/线程增长 |
| 固定 target 复用 | `test target-reuse-200 rounds=200 target=0` | 200 | 实例号/旧 owner 不残留 |
| 会话关闭重开 | `test session-close-200 rounds=200` | 200 | 盘清空、可重开、无残留 |
| 并发建删 | `test concurrency-add-remove threads=8 rounds=500` | 8×500 | 无 UAF、无重复释放 |
| 同 target 建盘竞争 | `test create-race threads=8 target=0 rounds=200` | 8×200 | 每轮只有一个胜者 |
| 同盘并发删除 | `test remove-race threads=8 rounds=200` | 8×200 | 一个 `Ok(Some)`，其余 `Ok(None)` |
| close/remove 竞争 | `test close-remove-race rounds=200` | 200 | 不出现部分释放、不硬挂 |
| 外部 I/O + 删除/弹出 | `test hold disks=4 name_prefix=ydtest` + 管理员脚本直接读写 `\\.\PhysicalDriveN` | 20 | 在途写、安全删除/冷拔、worker 停止 |
| 网络 pause/renegotiate | `test pause-renegotiate ... rounds=200` | 200 | 预暂停 ack 扣留、版本正确 |
| 网络断线重连 | `test network-reconnect ... rounds=200` | 200 | target 保留、cache/staging 不丢 |
| 强杀/看门狗 | `test hold` + 强杀/`NtSuspendProcess` | 20 | 盘移除、会话 broken、无残留进程 |

前 8 项不依赖 server；网络两项需要 server 环境，单独排。每项分 debug + Verifier
和 release；release 硬挂只在可丢弃 VM 上做一次。

## 6. 预算检测

- YDDR：`diag start` 后，`appkernel-disk-wait` probe 对 AppKernel 的 RemoveRetry、
  两次 join、回调排空、sweep 超过 5 秒开现有 incident/snapshot。
- rust-cli watchdog：每 500ms 检查 `last_progress_tick`；超过 `stall_ms`（默认 5000）
  打印一次完整 `test status`，`abort_on_stall=1` 时置 stop。它不依赖 YDDR，覆盖
  BackendRust 的 media/adopt/removing 等待。
- 两者都只诊断，不自动恢复；测试最终以错误/stall/`BUDGET_EXCEEDED`/bugcheck 判失败。

## 7. VM 执行

1. 构建 debug/release rust-cli 和驱动包；`devtidy install` 安装。
2. 确认 `Get-Disk` 能看到测试盘；打开 Driver Verifier（Special Pool、Pool Tracking、
   Force IRQL、Deadlock Detection）和 WDF Verifier。
3. `diag start`，按矩阵逐项跑；每项记录命令、耗时、`test status`、`diag status`、
   事件日志、句柄/线程数。
4. 外部 I/O 项由管理员脚本执行：`test hold name_prefix=ydtest` → `Get-Disk` 按
   friendly name 找到 PhysicalDrive 编号 → `CreateFileW("\\.\PhysicalDriveN",
   GENERIC_READ|GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE,
   FILE_FLAG_NO_BUFFERING|FILE_FLAG_WRITE_THROUGH)` → 对齐 4K 的写/读/校验循环；
   同一时间触发 `rm target=<id>`、Explorer 弹出或 `test stop`。
5. 失败收集：rust-cli 输出、`C:\yumedisk-stage-*.log`、YDDR session 目录、
   bugcheck/dump；release 硬挂只记录并重启 VM。
6. `test stop` 后确认线程 join；超时报告并保留线程。`diag stop` 确认 final snapshot
   在 Backend 销毁前完成。

## 8. 文档与风险落点

- 新增 `docs/projects/rust-cli/test-commands.md`：命令语法、参数、预期错误、失败标准、
  `test status` 字段、永久命令说明。
- 更新 `docs/projects/driver/testing.md`：200 轮矩阵、VM 步骤、release 硬挂边界。
- 更新 rust-cli README/shell 帮助。
- 风险写回：
  - `docs/projects/driver/testing.md`：inf2cat 日期、Verifier 配置、release 硬挂；
  - `docs/projects/rust-cli/test-commands.md`：内存盘不覆盖网络/cache、外部 I/O 由管理员
    直接读写 `\\.\PhysicalDriveN`、`test stop` 卡住策略、close-remove-race 需可丢弃 VM；
  - `docs/projects/server/network.md` / tauri 文档：renegotiate 无超时、C5 DNS/TCP、
    SyncGate 慢链路；
  - `docs/projects/yddr/runtime.md`：budget probe 仅诊断，未端到端验证。

## 9. YDDR 与 rust-cli 的适配核查

历史结论：rust-cli 不是没接 YDDR，而是**接入早、后续有一次只改了 tauri**。

- `ded51004`（2026-08-04）rust-cli 首次接入 YDDR：`diag start/status/stop`、WinAPI
  sidecar、process provider、日志根目录和 shutdown 顺序。
- `9f752796`、`795b7b8f`、`dad20d0c`（2026-08-05/06）统一 incident/snapshot 和
  product 适配时，rust-cli 也同步改过；当前 rust-cli 有
  `register_host_snapshot_providers`、network/cache snapshot、remote close 和
  network disconnect 观测。
- `291ae355`（2026-08-12）“bound incident capture and normalize async cancellation”
  给 tauri 增加了 `with_lifecycle_timeout(Duration::from_secs(60))`，并加强
  `build.rs` 构建/嵌入 `yddr-winapi.dll`；rust-cli 当时没有同步。
- 后续 `d2030387`、`edc84561` 反而是 tauri 删掉了一批观测点；当前 rust-cli 的
  BackendRust/mount 快照覆盖比 tauri 更全。

需要补的 rust-cli 适配：

1. **生命周期超时**：rust-cli 仍使用默认 5 秒；长压测、事故 final snapshot 和慢
   stop 容易超预算。改成和 tauri 一致的 60 秒，或至少给测试命令一个 60 秒配置。
2. **WinAPI sidecar 部署**：rust-cli 没有 `build.rs`，`yddr-winapi.dll` 必须手工放在
   `rust-cli.exe` 同目录；`cargo run` 或 VM 只拷 exe 时 `winapi` provider 是
   `unavailable`。计划新增 rust-cli 的 `build.rs`（复用 tauri 的 CMake 构建/复制逻辑，
   或抽公共 helper），构建后把 DLL 放到 exe 同目录；VM 测试包必须同时带 DLL。
3. **预算诊断可见性**：本轮新增 `register_budget_probe` 后，rust-cli 注册了
   `appkernel-disk-wait`，但 `diag status` 没有 probe 数、过期次数和当前阶段。给 YDDR
   `DiagnosticStatus` 加 `BudgetRegistryStatus`，在 rust-cli report 和 `test status`
   输出；没有这一项，测试只能看到 incident，看不到预算探针本身。
4. **测试命令与 YDDR 的关系**：`test` 不自动 start/stop YDDR；VM 流程显式
   `diag start` → 跑测试 → `diag stop`。`test status` 只读取 `diag status` 摘要，
   不改变诊断生命周期。
5. **不需要移植 tauri 的 UI 控制面**：rust-cli 已有文本 `diag` 命令；tauri 的
   `STATUS_CHANGED_EVENT`/设置页快照不属于 CLI。

## 10. 已确认

1. `test stop` 的 join 超时后：报告“线程仍在”并保留线程，不强制进程退出；现场留给
   debugger/YDDR/process dump。
2. 外部 I/O 不使用 `diskspd`：由管理员脚本直接对测试盘的
   `\\.\PhysicalDriveN` 做读写。测试盘通过唯一 `name_prefix` 和 `Get-Disk` 识别，
   使用对齐的 4K 读写循环；只允许在可丢弃 VM 上做。
3. 本次先实现前 8 项本地/驱动项；`pause-renegotiate` 和 `network-reconnect` 需要
   server 环境，单独排期。
4. 致命错误不接 `MiniDumpWriteDump`：先用 backend debug snapshot、
   `snapshot_log_lines`、`try_worst_disk_wait_state` 和 YDDR incident/snapshot；
   需要进程 dump 时再单独立项。
