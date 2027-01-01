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

`cache` 是一个独立 Rust crate，在左侧“任意字节范围 I/O”和右侧标准 ByteIO 之间插入一层块缓存；同时通过 C 公共头 `cache/include/yumedisk_cache.h` 导出组件入口。

当前约定：

- 左侧面对上层 `read_at/write_at` 风格的字节请求；`Cache<R>` 自身实现标准 `byteio::ByteIo`，`size_bytes` 取下层容量
- 右侧只依赖标准 `byteio::ByteIo`，接受任意 offset/length，读写填充与 `flush` 通过公共 ABI 调用
- `flush` 先排空本层脏块，再按下层 ByteIO 契约调用下层 `flush`；下层 `UNSUPPORTED`/失败不被本地排空掩盖
- 内部主线：
  - touched block 计算
  - 前台读写编排
  - cache state
  - resident
  - flush
  - execution / heavy_io_gate
  - worker runtime

默认使用 4 KiB 块 + 32 KiB readahead + large I/O 旁路 + range 级 flush。

更细的设计说明见：

- [docs/projects/cache/README.md](../docs/projects/cache/README.md)
- [docs/projects/cache/components.md](../docs/projects/cache/components.md)

## 2. crate 根公开面

| 名称 | 类型 | 说明 |
| --- | --- | --- |
| `Cache` | struct | 主缓存对象 |
| `CacheConfig` | struct | 配置 |
| `CacheError` | enum | 统一错误类型 |
| `CacheFault` | 内部故障的诊断细节 |
| `CacheIoStatus` | alias | 重导出 `byteio::Status`（后端状态） |
| `ByteIo` | trait | 重导出标准 ByteIO trait，右侧 I/O 抽象 |
| `CacheDiagnosticHandle` | struct | 弱引用、非阻塞的诊断句柄 |
| `CacheDiagnosticSnapshot` | struct | 诊断快照 |
测试 / 观测公开面只在以下条件下暴露：

- `cfg(test)`
- 或启用 feature `test-hooks`

对应入口：

| 名称 | 说明 |
| --- | --- |
| `test_support` | 测试 I/O、hook、快照、性能统计、不变量检查 |

## 3. 公开接口表

### 3.1 右侧 `ByteIo`

右侧实现标准 `byteio::ByteIo`（ABI 1 的 Rust 绑定，规范见 `byteio/SPEC.md`）：

```rust
pub trait ByteIo: Send + Sync + 'static {
    fn size_bytes(&self) -> u64;
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), byteio::Status>;
    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), byteio::Status>;
    fn fill_range(&self, offset: u64, length: u64, value: u8) -> Result<(), byteio::Status>;
    fn flush(&self) -> Result<(), byteio::Status>;
}
```

`offset/length` 不要求块对齐；cache 的 resident 块读取通常按块对齐，flush 可以提交任意范围。成功必须完成整个请求；`write_at` 成功即允许 Cache 释放对应脏数据，不等同于断电持久化。后端错误用 `byteio::Status`（`OUT_OF_RANGE` / `READ_ONLY` / `IO_ERROR` / `UNSUPPORTED` / `INVALID_STATE` 等），Cache 在边界映射到 `CacheError::BackendIo` 或 ByteIO 状态。调用方维护盘大小、尾块补零和后端生命周期；下层提供者必须活到 Cache 销毁之后。缓存活跃时不要绕过它修改同一介质；宿主需要走独立写路径时，须先停止新写、刷空并保证后续不会使用旧缓存。

### 3.2 `Cache`

| 方法 | 返回 | 说明 |
| --- | --- | --- |
| `Cache::new(config, right)` | `Result<Cache<R>, CacheError>` | 校验并归一化配置，创建缓存实例并启动 worker |
| `config()` | `&CacheConfig` | 返回配置引用 |
| `read_at(offset, buffer)` | `Result<(), CacheError>` | 前台读接口（同时实现 `ByteIo::read_at`） |
| `write_at(offset, data)` | `Result<(), CacheError>` | 前台写接口（同时实现 `ByteIo::write_at`；成功仅表示本地已接受） |
| `has_dirty_data()` | `bool` | resident 脏块或 pending/inflight 尚未清空，不做精确计数 |
| `flush_and_wait(timeout)` | `Result<(), CacheError>` | 触发 flush 并等待静稳，不调用下层 `flush` |
| `flush_all(timeout)` | `Result<(), byteio::Status>` | 先 `flush_and_wait` 排空本地脏块，再调用下层 `flush`；下层 `UNSUPPORTED`/失败原样返回 |
| `stop()` | `()` | 停止接受新工作；已在途调用完成或失败为 `Stopped`；实例仍由所有者释放 |
| `byteio()` | `Arc<dyn ByteIo>` | 返回标准 ByteIO 能力句柄；不延长已销毁 Cache 寿命 |
| `diagnostic_handle()` | `CacheDiagnosticHandle` | 弱引用、非阻塞的诊断句柄 |

`ByteIo for Cache<R>` 的 `size_bytes` 取 `right.size_bytes()`。前台读、写、填充在范围检查后按整笔请求协调，重叠且含写入的请求按登记顺序执行；读读与不相交范围可并行。后台写回不取前台范围锁，`write_at` 成功只表示本地已接受。`flush()` 调用 `flush_all(Duration::from_secs(5))`，在超时预算内等先前写入完成并排空本地脏块，调用下层 `flush` 返回后才放行后续写入；下层失败不得报成功。停止后 ByteIO 返回 `INVALID_STATE`，后端其他错误映射为 `IO_ERROR`。

停止顺序：宿主先停止新写并等待已进入的调用返回 → 排空（`flush_all` / `yumedisk_cache_flush`）→ `stop()` → 释放 `byteio()` 句柄及所有调用 → 销毁 Cache → 释放下层 ByteIO。`Drop` 停止派发并回收 worker，不保证刷空；已有调用若因后端阻塞无法返回，宿主须让后端返回或中断它。

仅测试 / `test-hooks` 公开的方法：

| 方法 | 说明 |
| --- | --- |
| `new_for_test(...)` | 创建带 hooks 的 cache |
| `debug_snapshot()` | 结构化内部快照 |
| `wait_stats_snapshot()` | 等待统计 |
| `heavy_io_stats_snapshot()` | 同步重 I/O 与 gate 统计 |
| `reset_heavy_io_stats()` | 清零同步重 I/O 统计 |

### 3.2.1 C 组件入口

公共头 `cache/include/yumedisk_cache.h`（`YUMEDISK_CACHE_ABI_VERSION == 1`）只管理实例并给出标准 ByteIO，不提供逐笔读写函数：

| 函数 | 行为 |
| --- | --- |
| `yumedisk_cache_config_default(out)` | 写入默认 `yumedisk_cache_config`（`abi_version`、`struct_size` 等） |
| `yumedisk_cache_create(lower, config, out_instance)` | 校验配置与下层 `byteio`（ABI 1），复制描述符；lower 提供者必须活到 destroy；失败输出空句柄并返回 ByteIO 状态 |
| `yumedisk_cache_byteio(instance, out_io)` | 返回实例持有的 `byteio` 描述符，有效期到 destroy/stop；无逐笔包装函数 |
| `yumedisk_cache_flush(instance, timeout_ms)` | 排空本地脏块并调用下层 `flush`；超时上限 60s；返回下层状态 |
| `yumedisk_cache_is_dirty(instance)` | 返回 1 有脏数据、0 干净、负的 ByteIO 状态表示失效句柄 |
| `yumedisk_cache_stop(instance)` | 停止接受新工作；之后 ByteIO 返回 `INVALID_STATE`；重复 stop 返回 `INVALID_STATE` |
| `yumedisk_cache_destroy(instance)` | 停止并销毁；先 `release_byteio` 再释放实例；失效/未知句柄被拒绝不崩溃 |

C 入口用整数 token 注册表保存实例；调用方必须先停止新调用并等待在途 ByteIO 调用返回，再调用 `stop`/`destroy`，不能使用失效句柄。

### 3.3 `CacheDiagnosticHandle` / `CacheDiagnosticSnapshot`

`Cache::diagnostic_handle()` 返回只持 `Weak` 的句柄；`try_snapshot()` 每一步都用
`try_lock`，抢不到就把对应 `*_available` 置 `false`。

| 字段 | 说明 |
| --- | --- |
| `cache_alive` | 句柄还指着一个活着的 cache |
| `state_available` | 本次取到了运行时状态 |
| `dirty_block_count` | 按块号去重统计 resident dirty 与 flush pending/inflight 覆盖块的并集 |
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
| `heavy_io_in_flight` | 共享 I/O 许可在途数 |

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

### 4.2 `read_at`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `offset` | `u64` | 上层字节偏移，可以不是块对齐 |
| `buffer` | `&mut [u8]` | 输出缓冲区，长度就是逻辑读长度 |

### 4.3 `write_at`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `offset` | `u64` | 上层字节偏移，可以不是块对齐 |
| `data` | `&[u8]` | 要写入的原始字节数据 |

### 4.4 `flush_and_wait`

| 参数 | 类型 | 说明 |
| --- | --- | --- |
| `timeout` | `Duration` | 最大等待时间 |

等待 resident 没有加载中或脏块、pending 和 inflight 均为空。不会阻止新的写入，不是所有前台读写的屏障。
最终排空前，宿主须先停止新写并等已进入的提交返回。超时只结束本次等待，不取消排队、在途写或重试。
后台写失败会保留数据并退避重试；调用方可能观察到的是排空超时。
`Drop` 停止派发并回收 worker，不强制刷空。已经派发的作业仍可执行；若后端长期阻塞，宿主负责让后端返回或中断它。

### 4.5 `CacheConfig::default()`

所有宿主共用以下默认值。`config.normalized()?` 与 `Cache::new` 使用同一套校验和归一化规则；`cache.config()` 返回实际生效值。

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

网络介质关闭的 `5s` 等待预算属于 `host-media`，不是 Cache 的内部定时器。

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

只决定 send worker 数。每个实例所有后端读写共享 4 个执行许可：设置为 1 不会将所有读取串行化，设置为 8 也不会突破总预算。

### 5.3 `CacheError` 常见项

| 错误 | 说明 |
| --- | --- |
| `InvalidConfig` | 配置非法，携带原因文本 |
| `InvalidRange` | 请求区间非法，携带 `offset` 与 `length` |
| `BackendIo` | 后端 I/O 失败，包含操作名和 `byteio::Status` |
| `TimedOut` | 等待刷写超时 |
| `Stopped` | 运行时已停止（ByteIO 映射为 `INVALID_STATE`） |
| `Internal(CacheFault)` | 内部故障；保留不变量、长度、重复块、溢出及线程启动失败等诊断细节 |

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
9. worker 在主状态锁内提交加载结果或写回确认，再唤醒等待者。

### 6.2 读路径

- resident ready -> 直接 copy。
- resident loading -> 等待 `WaitReason::RemoteLoad`，不会另发远端读。
- flush 命中 -> exec worker 先在 state 锁内 overlay pending/inflight，再把锁外缺口
  合并成一次远端读；返回块视图但不安装 resident。
- 单块缺失 -> foreground 插入 `LoadingRemote` 占位，把 `ReadJob::Remote`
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
- 与 inflight 重叠的提交等待 ack；pending 按新增覆盖字节计费，超限时等待容量释放；pending 为空允许一次超限提交。该限制不包括 resident 和 inflight，不是内存硬上限。
- pending 合并采用后写覆盖先写，`due_at` 取最早，后写不延长。
- scheduler 按 `due_at` 最老优先派发，单批受 `flush_batch_max_bytes` 软约束。
- ack 立即删除范围并释放容量；失败范围退回 pending 重试。

## 7. 常见踩坑

- `Cache::write_at()` 成功只表示本地 cache 已接受，不表示远端已确认。
- `flush_and_wait()` 会忽略合并窗口，把 resident dirty 和 flush pending
  全部推进；`Drop` 不保证刷空。
- large write 旁路只在请求范围完全不覆盖 resident 时生效；命中块缓存时
  仍然走普通写路径。
- large read 旁路只在左侧没有脏数据时生效；否则整笔回 cache 路径。
- readahead 只在连续单块读时触发；随机读和 stride 读不会预取。
- `readahead_bytes` 会被抬到块大小，不能小于块大小（除非为 `0`）。
- `NetworkMedia` 右侧的 `AlignedSession` 实现标准 `ByteIo`，接受任意范围；块对齐是 cache 的块模型，不是协议要求。

## 8. 测试座子说明

`test_support` 提供：

- `MemoryByteIo` / `FileBackedByteIo`：带结构化 I/O 日志的右侧 ByteIO 介质
- `IoFailureController`：按操作、块号、第 N 次调用注入失败
- `TestHooks` + `ManualGateController`：在 right 读写前后挂起
- `CacheSnapshot` / `debug_snapshot()`：resident、flush ranges
- `PerfScope` / `PerfReport`：right I/O、heavy I/O、等待统计
- `assert_snapshot_invariants(...)`：检查范围不重叠等结构不变量

## 9. 一句话结论

`cache` 用 4 KiB resident 块承接字节语义，用 range 级 flush 作为唯一远端写回队列和写出口；`Cache` 与 C 入口都提供标准 ByteIO，`flush` 先排空本地脏块再透传下层结果；large I/O 直通、连续读预取，所有 right I/O 统一走 `HeavyIoGate`。
