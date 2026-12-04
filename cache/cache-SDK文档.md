# cache SDK 文档

本文档只面向 `cache/` crate 的接入方，按当前代码整理：

- 公开接口表
- 参数表
- 取值表
- 核心逻辑
- 常见踩坑
- 测试座子说明

不展开内部模块细节和历史方案过程。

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

`cache` 是一个独立 Rust crate，在左侧“任意字节范围 I/O”和右侧 `AtIo` 之间插入一层块缓存。

当前约定：

- 左侧面对上层 `read_locked/write_locked` 风格的字节请求
- 右侧只依赖一个 `AtIo` 抽象，接受任意 offset/length
- 内部主线：
  - touched block 计算
  - orchestration
  - cache state
  - resident
  - flush
  - execution / heavy_io_gate
  - worker runtime

当前实现是 4 KiB 块 + 32 KiB readahead + large I/O 旁路 + range 级 flush。

更细的设计说明见：

- [docs/projects/cache/README.md](../docs/projects/cache/README.md)
- [docs/projects/cache/components.md](../docs/projects/cache/components.md)

## 2. crate 根公开面

| 名称 | 类型 | 说明 |
| --- | --- | --- |
| `Cache` | struct | 主缓存对象 |
| `CacheConfig` | struct | 配置 |
| `CacheError` | enum | 统一错误类型 |
| `RightIoErrorKind` | enum | 右侧 I/O 错误分类 |
| `AtIo` | trait | 右侧 I/O 抽象 |
| `CacheActivitySnapshot` | struct | 轻量活动快照 |
| `CacheDiagnosticHandle` | struct | 弱引用、非阻塞的诊断句柄 |
| `CacheDiagnosticSnapshot` | struct | 诊断快照 |
| `NetworkCacheDefaults` | struct | 网络盘 cache 的统一起点参数 |
| `NETWORK_QUIESCE_TIMEOUT` | const | 网络介质关闭时等待 cache 静稳的超时（`5s`） |
| `MAX_READAHEAD_BYTES` | const | readahead 窗口上限（`64 KiB`） |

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

`offset/length` 不要求块对齐；cache 的 resident 块读取通常按块对齐，
flush 可以提交任意范围。

### 3.2 `Cache`

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `Cache::new(config, right)` | `Result<Cache<R>, CacheError>` | 创建缓存实例并启动 worker |
| `config()` | `&CacheConfig` | 返回配置引用 |
| `right()` | `&R` | 返回右侧 `AtIo` 引用 |
| `read_locked(offset, buffer)` | `Result<(), CacheError>` | 前台读接口 |
| `write_locked(offset, data)` | `Result<(), CacheError>` | 前台写接口 |
| `activity_snapshot()` | `CacheActivitySnapshot` | 轻量活动快照 |
| `diagnostic_handle()` | `CacheDiagnosticHandle` | 弱引用、非阻塞的诊断句柄 |
| `wait_for_quiesce(timeout)` | `Result<(), CacheError>` | 等待自然静稳 |
| `flush_and_wait(timeout)` | `Result<(), CacheError>` | 触发 flush 并等待静稳 |

仅测试 / `test-hooks` 公开的方法：

| 方法 | 说明 |
| --- | --- |
| `new_for_test(...)` | 创建带 hooks 的 cache |
| `debug_snapshot()` | 结构化内部快照 |
| `wait_stats_snapshot()` | 等待统计 |
| `heavy_io_stats_snapshot()` | 同步重 I/O 与 gate 统计 |
| `reset_heavy_io_stats()` | 清零同步重 I/O 统计 |

### 3.3 `CacheActivitySnapshot`

```rust
pub struct CacheActivitySnapshot {
    pub dirty_block_count: usize,
    pub flush_inflight_range_count: usize,
}
```

| 字段 | 说明 |
| --- | --- |
| `dirty_block_count` | 按 `block_index` 去重的脏块数；来源是 resident dirty 和 flush pending/inflight 覆盖块 |
| `flush_inflight_range_count` | 当前正在写远端的范围数，只用于观测 |

`is_busy()` 只看 `dirty_block_count > 0`。

### 3.4 `CacheDiagnosticHandle` / `CacheDiagnosticSnapshot`

`Cache::diagnostic_handle()` 返回只持 `Weak` 的句柄；`try_snapshot()` 每一步都用
`try_lock`，抢不到就把对应 `*_available` 置 `false`。

| 字段 | 说明 |
| --- | --- |
| `cache_alive` | 句柄还指着一个活着的 cache |
| `state_available` | 本次取到了运行时状态 |
| `dirty_block_count` | 与 `CacheActivitySnapshot` 同义 |
| `flush_pending_range_count` / `flush_pending_bytes` | 待发送范围数和字节数 |
| `flush_inflight_range_count` / `flush_inflight_bytes` | 发送中范围数和字节数 |
| `flush_pending_limit_bytes` | pending 字节上限，用来判断容量压力 |
| `flush_due_range_count` | 已到期、等待派发的 pending 范围数 |
| `flush_oldest_pending_age_micros` | 最老 pending 范围已等待的时长 |
| `force_flush_requested` / `stop_requested` | 强制 flush 请求位与停止位 |
| `job_queues_available` | 本次取到了队列深度 |
| `exec_queue_depth` / `send_queue_depth` | exec / send 队列深度 |
| `oldest_exec_job_age_micros` / `oldest_send_job_age_micros` | 最老排队任务等待时长 |
| `heavy_io_available` | 本次取到了重 I/O 计数 |
| `heavy_io_global_in_flight` / `heavy_io_right_in_flight` | global / right 预算在途数 |

`*_available == false` 表示这次没抢到锁，不要当成 `0`。

## 4. 参数表

### 4.1 `CacheConfig`

```rust
pub struct CacheConfig {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    pub flush_merge_ttl: Duration,
    pub flush_pending_limit_bytes: usize,
    pub flush_batch_max_bytes: usize,
    pub readahead_bytes: u32,
    pub large_read_bypass_bytes: u32,
    pub large_write_bypass_bytes: u32,
}
```

| 字段 | 说明 |
| --- | --- |
| `fifo_capacity_blocks` | FIFO resident 容量 |
| `lru_capacity_blocks` | LRU resident 容量 |
| `block_size_bytes` | 逻辑块大小 |
| `dirty_scan_interval` | 后台扫描间隔，最小按 `100ms` 归一化 |
| `flush_io_parallelism` | send worker 数 |
| `flush_merge_ttl` | flush 合并窗口，夹在 `[100ms, 60s]` |
| `flush_pending_limit_bytes` | flush pending 字节上限；超限时提交阻塞并先发最老范围 |
| `flush_batch_max_bytes` | 单批派发字节软上限；单个超大范围不拆分 |
| `readahead_bytes` | 连续读预取窗口；`0` 关闭；非 0 时抬到块大小并压到 `64 KiB` |
| `large_read_bypass_bytes` | large read 旁路阈值；`0` 关闭 |
| `large_write_bypass_bytes` | large write 旁路阈值；`0` 关闭 |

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

网络盘的所有宿主使用同一组起点值，避免同一块盘在 `rust-cli` 和 `tauri-client`
上表现不同。

```rust
pub struct NetworkCacheDefaults {
    pub fifo_capacity_blocks: usize,
    pub lru_capacity_blocks: usize,
    pub block_size_bytes: u32,
    pub dirty_scan_interval: Duration,
    pub flush_io_parallelism: usize,
    pub flush_merge_ttl: Duration,
    pub flush_pending_limit_bytes: usize,
    pub flush_batch_max_bytes: usize,
    pub readahead_bytes: u32,
    pub large_read_bypass_bytes: u32,
    pub large_write_bypass_bytes: u32,
}
```

| 字段 | 默认值 |
| --- | --- |
| `fifo_capacity_blocks` | `12288` |
| `lru_capacity_blocks` | `6144` |
| `block_size_bytes` | `4 KiB` |
| `dirty_scan_interval` | `100ms`（小于 `100ms` 按 `100ms` 生效） |
| `flush_io_parallelism` | `4` |
| `flush_merge_ttl` | `3s` |
| `flush_pending_limit_bytes` | `64 MiB` |
| `flush_batch_max_bytes` | `4 MiB` |
| `readahead_bytes` | `32 KiB` |
| `large_read_bypass_bytes` | `64 KiB` |
| `large_write_bypass_bytes` | `64 KiB` |

`NETWORK_QUIESCE_TIMEOUT`（`5s`）用于网络介质关闭前等待 cache 静稳。

## 5. 取值表

### 5.1 `CacheConfig` 建议取值

| 项 | 建议 |
| --- | --- |
| `fifo_capacity_blocks` | `> 0` |
| `lru_capacity_blocks` | `> 0` |
| `block_size_bytes` | `> 0`，宿主默认 `4096` |
| `dirty_scan_interval` | 小于 `100ms` 按 `100ms` 归一化 |
| `flush_io_parallelism` | `> 0` |
| `flush_merge_ttl` | `[100ms, 60s]` |
| `flush_pending_limit_bytes` | `> 0` |
| `flush_batch_max_bytes` | `> 0` |
| `readahead_bytes` | `0` 或 `>= block_size`，上限 `64 KiB` |
| `large_*_bypass_bytes` | `0` 关闭；否则按请求长度判断 |

### 5.2 `flush_io_parallelism`

只约束 send worker 数，也就是同时写远端的范围数；不约束 remote load 或 flush 拼块。

### 5.3 `CacheError` 常见项

| 错误 | 说明 |
| --- | --- |
| `InvalidConfig` | 配置非法，携带原因文本 |
| `InvalidRange` | 请求区间非法，携带 `offset` 与 `length` |
| `BufferTooSmall` | 目标缓冲区放不下本次块数据 |
| `ArithmeticOverflow` | 区间或块计算溢出 |
| `InvalidBlockDataLength` | resident 块数据长度与块大小不一致 |
| `InvalidValidLength` | `valid_len` 超出块大小 |
| `RightIo` | 右侧 `AtIo` 出错，携带 `operation`、`RightIoErrorKind`、`detail` |
| `ResidentBlockAlreadyExists` | 同一个块被重复挂进 resident |
| `TimedOut` | `flush/quiesce` 超时 |
| `Stopped` | cache 正在停止 |
| `InvariantViolation` | 内部状态不变量被破坏 |
| `NotImplemented` | 当前实现未提供该能力 |

## 6. 核心逻辑

### 6.1 总体路径

1. 上层传入任意字节范围。
2. cache 计算 touched blocks。
3. orchestration 先判断 large read / large write 旁路；large read 旁路在调用线程直接走
   `HeavyIoGate -> right.read_at`。
4. 非旁路读在 touched blocks 不少于两个、且至少有两个块同时缺失（resident 未 Ready
   且 flush 无数据）时，先尝试“缺失块跨度”整段读；否则逐块裁决 resident / flush / remote。
5. foreground 做 touched 计算、resident copy/patch、flush overlay、flush submit 和等待；
   单块远端读只 enqueue 给 exec worker 后等回复；多块缺失跨度的远端读在调用线程同步
   执行，调用线程会被远端 I/O 阻塞。
6. exec worker 处理单块 remote load（含 readahead）、flush 命中块的组装，以及它们的
   远端缺口读。
7. send worker 只处理 flush range -> `right.write_at`。
8. 所有 right I/O 经过 `HeavyIoGate`。
9. transitions 回交 resident 完成态。

### 6.2 读路径

- resident ready -> 直接 copy。
- resident loading -> 等待 `RemoteLoadInProgress`，不会另发远端读。
- flush 命中 -> exec worker 先在 state 锁内 overlay pending/inflight，再把锁外缺口
  合并成一次远端读；返回块视图但不安装 resident。
- 单块缺失 -> foreground 插入 `LoadingRemote` 占位，把 `LoadRemoteForForegroundRead`
  enqueue 给 exec worker；worker 按 readahead 窗口读远端并安装 resident（读取失败会撤销
  占位块），foreground 等回复。
- 多块缺失 -> 从最低缺失块起点读到最高缺失块终点，由调用线程同步执行一次远端读
  （同时等待 `HeavyIoGate` 预算，调用线程会被阻塞）。返回后按块落地：
  - resident 已 Ready -> 直接 copy。
  - 被 flush 覆盖 -> 在锁内 `overlay_block` 生成视图并回填调用方 buffer，
    **不安装 resident**，也绝不把整段读回来的远端字节当成本块数据。
  - 其余缺失块 -> best-effort `try_insert_ready`；FIFO 满时只返回、不缓存。
- 跨度路径不推进 readahead 爬坡；readahead 只在单块缺失读触发，窗口按
  `block -> 4x -> 配置值` 爬坡，上限 `64 KiB`。

### 6.3 写路径

- resident ready -> patch + `dirty_ranges`。
- resident miss -> 不读远端、不做 RMW，把本次写的实际字节范围直接提交 flush：
  - 覆盖整块 -> `Immediate`
  - 局部写 -> `Hold { flush_merge_ttl }`
- flush 覆盖该块时不再拼块安装 resident，新写的字节只是并进 pending。

### 6.4 flush

- 远端写只有一个出口：send worker。
- pending 与 inflight 内部互不重叠，两者之间也不重叠。
- 与 inflight 重叠的提交等待 ack；pending 字节超限时等待容量释放。
- pending 合并采用后写覆盖先写，`due_at` 取最早，后写不延长。
- scheduler 按 `due_at` 最老优先派发，单批受 `flush_batch_max_bytes` 软约束。
- ack 立即删除范围并释放容量；失败范围退回 pending 重试。

## 7. 常见踩坑

- `write_locked()` 成功只表示本地 cache 已接受，不表示远端已确认。
- `flush_and_wait()` / `wait_for_quiesce()` 才会忽略合并窗口，把 resident dirty 和 flush pending
  全部推进；`Drop` 不保证刷空。
- large write 旁路只在请求范围完全不覆盖 resident 时生效；命中块缓存时
  仍然走普通写路径。
- large read 旁路只在左侧没有脏数据时生效；否则整笔回 cache 路径。
- readahead 只在连续单块读时触发；随机读和 stride 读不会预取。
- `readahead_bytes` 会被抬到块大小，不能小于块大小（除非为 `0`）。
- `DiskSessionAtIo` 接受任意范围；块对齐是 cache 的块模型，不是协议要求。

## 8. 测试座子说明

`test_support` 提供：

- `MemoryAtIo` / `FileBackedAtIo`：带结构化 I/O 日志的右侧介质
- `IoFailureController`：按操作、块号、第 N 次调用注入失败
- `TestHooks` + `ManualGateController`：在 right 读写前后挂起
- `CacheSnapshot` / `debug_snapshot()`：resident、flush ranges
- `PerfScope` / `PerfReport`：right I/O、heavy I/O、等待统计
- `assert_snapshot_invariants(...)`：检查范围不重叠等结构不变量

## 9. 一句话结论

`cache` 用 4 KiB resident 块承接字节语义，用 range 级 flush 作为唯一脏数据层
和远端写出口；large I/O 直通、连续读预取，
所有 right I/O 统一走 `HeavyIoGate`。
