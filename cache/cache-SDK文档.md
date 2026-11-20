# cache SDK 文档

本文档只面向 `cache/` crate 的接入方，按当前代码整理以下内容：

- 公开接口表
- 参数表
- 取值表
- 核心逻辑
- 常见踩坑
- 测试座子说明

不再展开内部模块细节、状态机实现细枝末节和历史方案过程。

## 目录

- `1. 定位`
- `2. crate 根公开面`
- `3. 公开接口表`
- `4. 参数表`
- `5. 取值表`
- `6. 核心逻辑`
- `7. 常见踩坑`
- `8. 测试座子说明`
- `9. 一句话结论`

## 1. 定位

`cache` 是一个独立 Rust crate，目标是在左侧“任意字节范围 I/O”和右侧“固定块 I/O”之间插入一层块缓存。

当前约定：

- 左侧面对上层 `read_locked/write_locked` 风格的字节请求
- 右侧只依赖一个 `AtIo` 抽象
- 内部主线是：
  - touched block 计算
  - orchestration
  - cache state
  - resident
  - pre_write
  - temp
  - execution / heavy_io_gate
  - worker runtime

当前实现里：

- `temp v3` 已经收住 temp 命中和短窗口一致性问题
- `pre_write v1` 已经进入代码，承接 `resident miss + authoritative temp miss` 的冷写块

更细的性能回归说明见 [性能指标](../docs/projects/cache/perf.md)。

如果需要看组件划分，当前入口在：

- [docs/projects/cache/README.md](../docs/projects/cache/README.md)
- [docs/projects/cache/components.md](../docs/projects/cache/components.md)

## 2. crate 根公开面

当前 crate 根默认只公开以下内容：

| 名称 | 类型 | 说明 |
| --- | --- | --- |
| `Cache` | struct | 主缓存对象 |
| `CacheConfig` | struct | 配置 |
| `TempBackendKind` | enum | temp backend 类型 |
| `CacheError` | enum | 统一错误类型 |
| `RightIoErrorKind` | enum | 右侧 I/O 错误分类 |
| `AtIo` | trait | 右侧块 I/O 抽象 |
| `CacheActivitySnapshot` | struct | 轻量活动快照 |
| `CacheDiagnosticHandle` | struct | 弱引用、非阻塞的诊断句柄 |
| `CacheDiagnosticSnapshot` | struct | 诊断快照 |
| `NetworkCacheDefaults` | struct | 网络盘 cache 的统一起点参数 |
| `NETWORK_QUIESCE_TIMEOUT` | const | 网络介质关闭时等待 cache 静稳的超时（`5s`） |
| `NETWORK_TEMP_ROOT_NAME` | const | 网络 cache 在宿主 temp 根下的目录名（`yumedisk-network-media`） |

测试 / 观测公开面只在以下条件下暴露：

- `cfg(test)`
- 或启用 feature `test-hooks`

对应入口：

| 名称 | 说明 |
| --- | --- |
| `test_support` | 测试 I/O、hook、快照、性能统计、不变量检查 |

## 3. 公开接口表

### 3.1 `AtIo`

```rust
pub trait AtIo: Send + Sync {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError>;
    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError>;
}
```

| 方法 | 说明 |
| --- | --- |
| `read_at` | 从右侧介质读取一段字节到缓冲区 |
| `write_at` | 把一段字节写到右侧介质 |

### 3.2 `Cache`

接入方默认只需要下面这些方法：

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `Cache::new(config, right)` | `Result<Cache<R>, CacheError>` | 创建缓存实例并启动 worker |
| `config()` | `&CacheConfig` | 返回配置引用 |
| `right()` | `&R` | 返回右侧 `AtIo` 引用，主要给调试或测试 |
| `read_locked(offset, buffer)` | `Result<(), CacheError>` | 前台读接口 |
| `write_locked(offset, data)` | `Result<(), CacheError>` | 前台写接口 |
| `activity_snapshot()` | `CacheActivitySnapshot` | 返回轻量活动快照 |
| `diagnostic_handle()` | `CacheDiagnosticHandle` | 取一个弱引用、非阻塞的诊断句柄 |
| `wait_for_quiesce(timeout)` | `Result<(), CacheError>` | 等待自然静稳 |
| `flush_and_wait(timeout)` | `Result<(), CacheError>` | 触发 flush 并等待静稳 |

仅测试 / `test-hooks` 公开的方法：

| 方法 | 说明 |
| --- | --- |
| `new_for_test(...)` | 创建带 hooks 的 cache |
| `new_for_test_with_temp_failures(...)` | 创建带 temp 故障注入的 cache |
| `debug_snapshot()` | 结构化内部快照 |
| `take_temp_io_log()` | 取 temp I/O 日志 |
| `temp_io_stats_snapshot()` | 取 temp I/O 统计 |
| `wait_stats_snapshot()` | 取等待统计 |
| `temp_concurrency_snapshot()` | 取 temp 并发统计 |
| `heavy_io_stats_snapshot()` | 取同步重 I/O 与 gate 统计 |
| `reset_heavy_io_stats()` | 清零同步重 I/O 统计 |
| `reset_temp_concurrency()` | 清零 temp 并发统计 |

### 3.3 `CacheActivitySnapshot`

```rust
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub active_temp_op_count: usize,
    pub pre_write_count: usize,
}
```

| 方法 | 说明 |
| --- | --- |
| `is_busy()` | 只要 `dirty_block_count > 0` 就返回 `true`，表示还有没写到远端的脏数据 |

字段语义补充：

- `dirty_block_count`
  - 按 `block_index` 去重后的脏块数
  - 来源是 resident dirty 块、`Alive temp` 块和 `pre_write` 元素；同一块同时出现在多个来源时只计一次
- `active_temp_op_count`
  - 当前 active temp 操作数，包括 `SnapshotWrite / Flush / Delete`
  - 只用于观测，不参与 `is_busy()` 判定
- `pre_write_count`
  - 当前 `pre_write` 元素数

### 3.4 `CacheDiagnosticHandle` / `CacheDiagnosticSnapshot`

`Cache::diagnostic_handle()` 返回一个只持 `Weak` 的句柄，供外部诊断线程查询，
`windows/rust-cli` 与 `tauri-client` 的网络盘都这样接。

`CacheDiagnosticHandle::try_snapshot()` 不阻塞：每一步都用 `try_lock`，抢不到就把对应的
`*_available` 位置 `false`；cache 已经析构时返回默认快照。

| 字段 | 说明 |
| --- | --- |
| `cache_alive` | 句柄还指着一个活着的 cache |
| `state_available` | 本次取到了运行时状态 |
| `dirty_block_count` | 按 `block_index` 去重后的脏块数，与 `CacheActivitySnapshot` 同义 |
| `active_temp_op_count` | 当前 active temp 操作数，只用于观测，不参与 busy 判定 |
| `pre_write_count` | 当前 `pre_write` 元素数，与 `CacheActivitySnapshot` 同义 |
| `temp_live_count` | 当前 `Alive temp` 数 |
| `temp_flush_in_flight_count` | 当前处理中的 temp flush 数 |
| `foreground_dirty_eviction_waiters` | 正在等 dirty 淘汰的前台请求数 |
| `force_flush_requested` / `stop_requested` | 强制 flush 请求位与停止位 |
| `job_queues_available` | 本次取到了队列深度 |
| `exec_queue_depth` / `send_queue_depth` | exec / send 队列深度 |
| `oldest_exec_job_age_micros` / `oldest_send_job_age_micros` | 最老排队任务的等待时长 |
| `heavy_io_available` | 本次取到了重 I/O 计数 |
| `heavy_io_global_in_flight` / `heavy_io_temp_local_in_flight` / `heavy_io_right_in_flight` | 三类重 I/O 预算的在处理数 |

`*_available == false` 表示这次没抢到锁，不要当成 `0`。

## 4. 参数表

### 4.1 `CacheConfig`

```rust
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub temp_io_parallelism: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
    pub temp_backend: TempBackendKind,
    pub temp_slots: usize,
    pub temp_dir: PathBuf,
}
```

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `fifo_capacity_blocks` | `usize` | FIFO resident 容量 |
| `lru_capacity_blocks` | `usize` | LRU resident 容量 |
| `block_size_bytes` | `u32` | 逻辑块大小 |
| `dirty_scan_interval` | `Duration` | 后台扫描间隔，最小按 `100ms` 归一化 |
| `temp_io_parallelism` | `usize` | send worker 数，只约束 `Alive temp -> right.write_at` 并发 |
| `pre_write_slots` | `usize` | `pre_write` 元素上限，按块元素个数计 |
| `pre_write_ttl` | `Duration` | `pre_write` partial 元素到龄门槛，最小按 `100ms` 归一化 |
| `temp_backend` | `TempBackendKind` | temp backend 类型 |
| `temp_slots` | `usize` | authoritative temp slot 上限 |
| `temp_dir` | `PathBuf` | `File` backend 下的 temp 根目录 |

### 4.2 `read_locked`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `offset` | `u64` | 上层字节偏移，可以不是块对齐 |
| `buffer` | `&mut [u8]` | 输出缓冲区，长度就是逻辑读长度 |

### 4.3 `write_locked`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `offset` | `u64` | 上层字节偏移，可以不是块对齐 |
| `data` | `&[u8]` | 要写入的原始字节数据 |

### 4.4 `wait_for_quiesce` / `flush_and_wait`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `timeout` | `Duration` | 最大等待时间 |

### 4.5 `NetworkCacheDefaults`

网络盘的所有宿主使用同一组起点值，避免同一块盘在 `rust-cli` 和 `tauri-client` 上表现不同。

```rust
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub temp_io_parallelism: usize,
    pub temp_slots: usize,
    pub pre_write_slots: usize,
    pub pre_write_ttl: Duration,
}
```

| 字段 | 默认值 |
| --- | --- |
| `fifo_capacity_blocks` | `1536` |
| `lru_capacity_blocks` | `768` |
| `block_size_bytes` | `32 KiB` |
| `dirty_scan_interval` | `50ms` |
| `temp_io_parallelism` | `64` |
| `temp_slots` | `384` |
| `pre_write_slots` | `768` |
| `pre_write_ttl` | `3s` |

`NETWORK_QUIESCE_TIMEOUT`（`5s`）用于网络介质关闭前等待 cache 静稳；
`NETWORK_TEMP_ROOT_NAME`（`yumedisk-network-media`）是 `File` backend 在宿主 temp 根下
使用的目录名。

## 5. 取值表

### 5.1 `TempBackendKind`

| 值 | 说明 |
| --- | --- |
| `File` | 使用文件 temp |
| `Memory` | 使用内存 temp |

### 5.2 `CacheConfig` 建议取值

| 项 | 建议 |
| --- | --- |
| `fifo_capacity_blocks` | `> 0` |
| `lru_capacity_blocks` | `> 0` |
| `block_size_bytes` | `> 0`，当前建议起点可先用 `32 KiB` |
| `dirty_scan_interval` | 小于 `100ms` 会统一按 `100ms` 归一化，不再接受更小的实际值 |
| `temp_io_parallelism` | `> 0`；组件本身不内建默认值，由宿主按 send 压力决定 |
| `pre_write_slots` | `> 0`；组件本身不内建默认值，由宿主按冷写并发决定 |
| `pre_write_ttl` | `>= 100ms`；小于 `100ms` 会统一按 `100ms` 归一化 |
| `temp_slots` | `> 0`，实际接入建议至少 `2` |
| `temp_dir` | `File` backend 下要求目录可写；`Memory` backend 下不参与实际 I/O |

### 5.3 `temp_slots` 当前语义

当前代码里，`temp_slots` 不是“目录中文件个数限制”，而是 slot 预算：

- 约束 `Alive temp` 数
- 约束会新建 `Alive temp` 的 pending slot claim 数

不再占 slot 的对象：

- `DeadPendingDelete`
- `temp.delete` 收尾

### 5.4 `temp_io_parallelism` 当前语义

当前代码里，`temp_io_parallelism` 是 send 并发预算：

- 约束 `Flush`

不参与这条预算的对象：

- `SnapshotWrite`
- `pre_write` drain
- `Delete`
- 读 miss / 写 miss 触发的 foreground job

### 5.5 `CacheError` 常见项

| 错误 | 说明 |
| --- | --- |
| `InvalidConfig` | 配置非法，携带原因文本 |
| `InvalidRange` | 请求区间非法，携带 `offset` 与 `length` |
| `BufferTooSmall` | 目标缓冲区放不下本次块数据，携带 `context`、期望值与实际值 |
| `ArithmeticOverflow` | 区间或块计算溢出 |
| `InvalidBlockDataLength` | resident 块数据长度与块大小不一致 |
| `InvalidValidLength` | `valid_len` 超出块大小 |
| `MisalignedRightIo` | 右侧 I/O 未按块对齐 |
| `TempIo` | temp I/O 出错，携带 `operation`、`path`、`ErrorKind` |
| `RightIo` | 右侧 `AtIo` 出错，携带 `operation`、`RightIoErrorKind`、`detail` |
| `ResidentBlockAlreadyExists` | 同一个块被重复挂进 resident |
| `TimedOut` | `flush/quiesce` 超时 |
| `Stopped` | cache 正在停止 |
| `InvariantViolation` | 内部状态不变量被破坏 |
| `NotImplemented` | 当前实现未提供该能力 |

## 6. 核心逻辑

### 6.1 总体路径

当前主线固定理解为：

1. 上层传入任意字节范围
2. cache 计算 touched blocks
3. orchestration 逐块做 resident / pre_write / temp / remote 裁决
4. foreground 只做 enqueue / wait / retry，不直接执行 `temp/right` 同步 I/O
5. job runtime 把 exec job 和 send job 分开排队
6. execution 作为唯一同步重 I/O 落点，统一经过 `HeavyIoGate`
7. transitions 回交 resident、pre_write、temp catalog 和 waiter 完成态

当前内部结构已经收为：

- `touched/mod.rs`
- `cache/execution.rs`
- `cache/heavy_io_gate.rs`
- `cache/lifecycle.rs`
- `cache/diagnostics.rs`
- `cache/state/actions.rs`
- `cache/state/temp_catalog.rs`
- `cache/state/waiters.rs`
- `resident/mod.rs`
- `resident/list.rs`
- `pre_write/entry.rs`
- `pre_write/catalog.rs`
- `pre_write/ranges.rs`
- `cache/orchestration/planning.rs`
- `cache/orchestration/foreground.rs`
- `cache/orchestration/jobs.rs`
- `cache/orchestration/worker/spawn.rs`
- `cache/orchestration/worker/scheduler.rs`
- `cache/orchestration/worker/executor.rs`
- `cache/orchestration/worker/send.rs`
- `cache/orchestration/worker/helpers.rs`
- `cache/orchestration/transitions.rs`
- `temp/backend.rs`
- `temp/file.rs`
- `temp/memory.rs`

其中：

- `foreground` 只负责前台循环、排队、等待和重判
- `jobs` 只负责 exec/send 队列；`worker/helpers.rs` 只放 worker 侧的任务转换、回复与唤醒辅助
- `execution` 是唯一同步重 I/O 落点
- `transitions` 是跨 resident / pre_write / temp catalog / waiter 状态迁移的统一提交口
- `lifecycle.rs` 只放 `wait_for_quiesce` / `flush_and_wait` 与 `Drop`
- `worker` 目录按角色拆成 spawn / scheduler / executor / send：`spawn` 创建线程，`scheduler` 只做动作选择与派发，`executor` 处理 exec job，`send` 只处理 temp flush
- `diagnostics.rs` 只放诊断句柄与快照采集

对应组件文档：

- [touched](../docs/projects/cache/touched.md)
- [resident](../docs/projects/cache/resident.md)
- [pre_write](../docs/projects/cache/pre_write.md)
- [temp](../docs/projects/cache/temp.md)
- [cache state](../docs/projects/cache/state.md)
- [orchestration](../docs/projects/cache/orchestration.md)
- [execution](../docs/projects/cache/execution.md)
- [worker runtime](../docs/projects/cache/worker.md)

### 6.2 读逻辑

当前读路径：

1. resident hit：
   - 直接返回
2. resident miss 且命中 `spilled_dirty(Alive)`：
   - 由 foreground job 从 temp 取数
   - 只服务当前请求
   - 不安装 resident
3. resident miss 且 temp miss，但命中 `pre_write`：
   - 若已覆盖整块，直接物化
   - 若仍未覆盖整块，先 remote read 整块再叠加覆盖
   - 物化后安装 resident
4. resident miss 且 temp / `pre_write` 都不可用：
   - 从右侧按整块读取
   - 安装到 resident

### 6.3 写逻辑

当前写路径：

1. resident hit：
   - 直接 patch resident
2. resident miss 且命中 `spilled_dirty(Alive)`：
   - 由 foreground job 从 temp 取整块
   - 安装到 resident
   - 再 patch
3. resident miss 且 authoritative temp miss：
   - 先把局部写合并进 `pre_write`
   - 满整块时优先 enqueue `pre_write -> temp`
   - 不足整块时继续停留在 `pre_write`
4. `pre_write` 已满且当前写需要新建元素：
   - 先 enqueue 最老元素 drain
   - 成功腾槽位后重试当前写
   - 若 temp 预算也不足，则等待状态变化

### 6.4 `pre_write` 逻辑

当前 `pre_write` 的职责只有三件事：

- 合并同一逻辑块的局部冷写覆盖
- 在前台读命中时提供物化 snapshot
- 在满整块、到龄或容量回收时提供 drain snapshot

固定生命周期：

- `OpenPartial`
- `FullPendingPromote`
- `ReservedForReadMaterialize`
- `ReservedForTempDrain`

### 6.5 temp 逻辑

当前 temp 已经按 `temp v3` 确定：

- `Alive`：
  - 可作为 `spilled_dirty` 的权威数据源
- `DeadPendingDelete`：
  - 远端 ACK 之后进入
  - 立即释放 `Alive temp` slot
  - 新请求不再命中它
  - 已经在死亡前进入读路径的请求允许继续完成
- delete：
  - 不占 `temp_slots`
  - 由 worker 在旧 reader 清空后收尾

### 6.6 worker 逻辑

当前后台运行时固定拆成三类角色：

1. `scheduler worker`
   - 只做动作选择和派发，固定 1 个
2. `executor workers`
   - 处理 snapshot temp write、`pre_write` drain / 物化、temp install、remote load、retired temp delete
   - 数量固定为 `DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM`（`4`），不随配置变化
3. `send workers`
   - 只处理 `Alive temp -> right.write_at`
   - 数量直接取 `temp_io_parallelism`

调度优先级固定为：

1. 先 delete 可删 retired temp
2. 再 send 已有 temp
3. 在 scan tick 或强制 flush 时，再 drain 到龄 `pre_write`
4. 在 scan tick 或强制 flush 时，最后才为 resident dirty 新建 snapshot

`flush_and_wait()` 会把 `pre_write` 的到龄门槛压到 `0`，强制推进剩余元素。

### 6.7 后续性能回归

更细的回归说明见 [docs/projects/cache/perf.md](../docs/projects/cache/perf.md)。

## 7. 常见踩坑

### 7.1 接入层常见坑

- `AtIo` 必须自己保证介质范围合法；cache 不知道盘总大小。
- `AtIo` 必须把右侧错误映射成 `CacheError`。
- 不要一边通过 `Cache` 写，一边绕过 cache 直接写右侧介质，否则会破坏一致性。
- `write_locked()` 返回 `Ok(())` 只表示本地缓存接受成功，不表示远端已经确认。

### 7.2 配置常见坑

- `fifo_capacity_blocks == 0`、`lru_capacity_blocks == 0`、`temp_io_parallelism == 0`、`pre_write_slots == 0`、`temp_slots == 0` 都会直接报 `InvalidConfig`。
- `block_size_bytes == 0` 非法。
- `temp_dir` 在 `File` backend 下需要可写，且接入方应负责准备目录。

### 7.3 运行时语义常见坑

- `Drop` 当前不会保证 resident dirty、temp 和 `pre_write` 都刷空。
- `wait_for_quiesce()` 只是等自然静稳，不会主动强推 flush。
- `flush_and_wait()` 会主动触发 temp flush 和 `pre_write` drain，但超时仍可能返回 `TimedOut`。
- resident hit 不会因为别的 miss 在等 temp slot 而被整体冻结。
- 命中已有 `pre_write` 元素的合并写，不会因为 `pre_write` 已满而被连带阻塞。
- 前台请求虽然不再直接执行 `temp/right` I/O，但仍可能同步等待对应 job 完成。

### 7.4 当前性能相关坑

- 当前 hot path 已经基本健康。
- 更细的性能回归说明见 [docs/projects/cache/perf.md](../docs/projects/cache/perf.md)。

## 8. 测试座子说明

`test_support` 只在测试或 `test-hooks` 下公开，主要用于三类事情：

- 确定性功能测试
- 时序 / 并发窗口测试
- 性能与不变量回归

### 8.1 主要导出

| 分类 | 项 |
| --- | --- |
| 测试 I/O | `TestAtIo`、`MemoryAtIo`、`FileBackedAtIo`、`IoLogEntry`、`IoOperation`、`IoTimings` |
| 故障注入 | `FailureRuleId`、`IoFailureController`、`TempFailureController`、`TempFaultOperation` |
| Hook | `HookPoint`、`GateHook`、`StateDumpHook`、`ManualGateController`、`TestHooks` |
| 快照 | `CacheSnapshot`、`ResidentSnapshot`、`ResidentBlockSnapshot`、`PreWriteSnapshot`、`SpilledDirtySnapshot`、`ActiveTempOpSnapshot` |
| 等待辅助 | `wait_until()`、`wait_for_quiesce()`、`QuiesceTimeout` |
| 性能统计 | `PerfScope`、`PerfReport`、`WaitKind`、`WaitStatsSnapshot`、`TempIoStats`、`TempConcurrencySnapshot`、`HeavyIoStatsSnapshot`、`HeavyIoGateStatsSnapshot` |
| 不变量/压测 | `assert_runtime_invariants()`、`assert_quiesced_invariants()`、`assert_snapshot_invariants()`、`assert_temp_artifacts_cleared()`、`collect_temp_artifacts()`、`ReferenceModel`、`DeterministicRng` |
| 临时目录 | `TestTempDir` |

### 8.2 Hook 点

当前重要 hook 点包括：

| HookPoint | 说明 |
| --- | --- |
| `BeforeRightRead` | 右侧整块读前 |
| `AfterRightRead` | 右侧整块读后 |
| `BeforeRightWrite` | 右侧整块写前 |
| `AfterRightWrite` | 右侧整块写后 |
| `AfterTempRightWriteAckBeforeRetire` | temp flush 已获 ACK、但尚未 retire 完成 |
| `BeforeDirtyVictimSpillTempWrite` | dirty victim spill 到 temp 前 |
| `AfterDirtyVictimSpillTempWrite` | dirty victim spill 到 temp 后 |

### 8.3 `PerfReport` 当前重点字段

| 字段 | 说明 |
| --- | --- |
| `right_read_ops/right_write_ops` | 远端实际 I/O 次数 |
| `right_read_bytes/right_write_bytes` | 远端实际 I/O 字节数 |
| `temp_read_ops/temp_write_ops/temp_delete_ops` | temp 实际 I/O 次数 |
| `peak_right_in_flight` | 远端并发峰值 |
| `peak_temp_flush_in_flight` | send worker flush 并发峰值 |
| `peak_temp_live` | authoritative temp 存活峰值 |
| `temp_flush_completions` | temp flush 成功次数 |
| `foreground_heavy_io` / `worker_heavy_io` | 同步重 I/O 落在前台还是 worker |
| `heavy_io_gate` | `global / temp_local / right` 预算峰值与等待 |
| `wait_generic_*` | 通用等待 |
| `wait_temp_slot_*` | temp slot 等待 |

### 8.4 当前测试重点

当前测试座子已经能覆盖：

- temp v3 窗口回归
- spilled/temp 命中语义
- `pre_write` 冷写聚合、读物化和 worker drain
- temp slot 背压
- 多飞 temp flush
- 性能基线回归

当前后续最值得补强的是连续读写性能回归。

## 9. 一句话结论

当前 `cache` 的接入约定如下：

- hot path、temp 命中和 `pre_write` 冷写 miss 语义都已进入生产代码
- temp v3 已经解决短窗口一致性问题
- 前台已经收成“只裁决、排队、等待、重判”，同步重 I/O 全量下沉到 worker 执行层
- 后续性能回归见 [docs/projects/cache/perf.md](../docs/projects/cache/perf.md)
