# 运行约束

## 定位

本文只描述跨组件的全局运行约束。

组件自身的数据链、控制链、逻辑链、阻塞链，统一放回各组件文档：

- [resident.md](./resident.md)
- [flush.md](./flush.md)
- [state.md](./state.md)
- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
- [worker.md](./worker.md)

## 宿主接口范围

- 默认 `ro` 路径走 `Direct`：不创建 cache 状态、不启动 cache worker。
- 可写盘在 `cache_enabled=true` 时接入 cache；`cache_enabled=false` 时同样走 `Direct`。
- 显式例外：`NetworkMedia::bind_with_cache_policy(..., allow_cache_on_read_only=true)`
  且 `cache_enabled=true` 时，只读盘也构建 cache 并进入 `CachedRw`；`write_locked`
  仍在入口按只读拒绝，cache 只保存读块。该路径仅用于 `rust-cli` 开发者验证，
  `bind()` 默认不启用，产品默认只读盘仍走 `Direct`。开关说明、失效边界和
  `tauri-client` 暴露范围见 [rust-cli network](../rust-cli/network.md)。
- `cache` 左侧继续接受任意 `offset + len`。
- `cache` 右侧 `DiskSession::read_at/write_at` 接受任意 offset/length；
  块对齐只存在于 resident 的块模型，不是传输协议约束。
- `DiskSession` 内部继续吸收共享数据面单次 `64KiB` 限制。

`cache` 组件本身不负责：

- 盘总大小语义
- 协议拆片
- `NetworkMedia` 路径选择之外的会话复用策略

## 配置与归一化

当前代码里，下列配置必须为正数：

- `block_size_bytes`
- `fifo_capacity_blocks`
- `lru_capacity_blocks`
- `flush_io_parallelism`
- `flush_pending_limit_bytes`
- `flush_batch_max_bytes`

时间参数归一化：

- `dirty_scan_interval < 100ms` → `100ms`
- `flush_merge_ttl` 夹在 `[100ms, 60s]`

readahead 归一化：

- `readahead_bytes > 0` 时，先抬到 `block_size_bytes`，再压到 `64 KiB`
- `readahead_bytes == 0` 关闭 readahead
- 连续读窗口按 `block → 4×block → configured` 爬坡：第一次从 `block` 起，第二次
  `4×block`，第三次到 `configured` 上限；默认 `4 KiB → 16 KiB → 32 KiB`，`configured`
  上限 `64 KiB`。任何一次不连续读都把爬坡清零，回到请求多少读多少
  （代码见 `cache/src/cache/mod.rs` 的 `readahead_window`）。

large I/O 阈值：

- `large_read_bypass_bytes == 0` 关闭 large read 旁路
- `large_write_bypass_bytes == 0` 关闭 large write 旁路
- 默认都是 `64 KiB`

flush 派发门槛只有两条：写覆盖整块、请求达到 `large_write_bypass_bytes`，都走
`Immediate`。这里刻意不再单设 `flush_immediate_bytes`——它只在这两条路径上生效，
等于把同一个门槛表达两遍。要改“多大的写不再等合并窗口”，调 `bigwrite=`。

## 默认值

`NetworkCacheDefaults` 当前默认（本表是默认参数的唯一来源；`rust-cli` 的 `cc`
只在新建 mount 时覆盖这些默认值，语法见
[rust-cli network](../rust-cli/network.md#runtime-命令面与缓存开关)）：

| 字段 | 默认值 / 构造后生效值 |
| --- | --- |
| `fifo_capacity_blocks` | `1536 * 8` |
| `lru_capacity_blocks` | `768 * 8` |
| `block_size_bytes` | `4096` |
| `dirty_scan_interval`（结构体默认） | `50ms` |
| `dirty_scan_interval`（构造后生效） | `100ms` |
| `flush_io_parallelism` | `4` |
| `flush_merge_ttl` | `3s` |
| `flush_pending_limit_bytes` | `64 MiB` |
| `flush_batch_max_bytes` | `4 MiB` |
| `readahead_bytes` | `32 KiB` |
| `large_read_bypass_bytes` | `64 KiB` |
| `large_write_bypass_bytes` | `64 KiB` |

`dirty_scan_interval` 在 `Cache::new` 里按 `MIN_DIRTY_SCAN_INTERVAL`（`100ms`）归一化：
小于 `100ms` 的配置会被抬到 `100ms`，因此实际构造值不低于 `100ms`。

## flush 资源语义

- flush pending/inflight 只保存在内存，不落文件、不使用临时目录。
- pending 与 inflight 内部都保持范围互不重叠；两者之间也不重叠，重叠提交必须等待。
- 与 inflight 重叠的提交在 `state_changed` 上等待，ack 后继续。
- 前台提交和后台扫描遵守同一个 `flush_pending_limit_bytes`；超过容量时
  scheduler 至少派发一个最老范围，提交/扫描不能无界地把脏数据搬进 pending。
- 单批派发受 `flush_batch_max_bytes` 软约束；单个超大范围不拆分，
  由传输层继续按 `64 KiB` 拆帧。
- `flush_io_parallelism` 只表示 send worker 数。
- ack 立即删除范围并释放容量；ack 之后的新读 miss 走远端。
- 远端写只由 send worker 发起。

flush 组件内部的合并、计费、展平与重试细节见 [flush.md](./flush.md)。

## 同步重 I/O 执行范围

- 前台允许做：touched 计算、resident copy/patch、flush 内存提交、
  等待 / enqueue / retry。
- 前台也会同步执行远端读：large read 旁路和多块缺失的跨度读直接占用调用线程，
  而不是 enqueue 给 exec worker；它们同样经过统一执行口并受 `HeavyIoGate` 约束。
- 所有 right 同步 I/O 都必须经过 [execution](./execution.md) 的统一执行口。
- 所有这类 I/O 统一受 `HeavyIoGate(global / right)` 预算约束。

当前 `HeavyIoGate` 默认预算：

- `global = 4`
- `right = 4`

`flush_io_parallelism` 控 send worker 数，`HeavyIoGate` 控实际执行的 I/O 许可。

## flush / quiesce / stop 语义

- `wait_for_quiesce(timeout)`
  - 设置 `force_flush_requested`，忽略合并窗口
  - 等待 resident、flush 一起静稳
- `flush_and_wait(timeout)`
  - 设置 `force_flush_requested`
  - 唤醒 scheduler / send / job runtime
  - 忽略 TTL，把 resident dirty ranges 全部提交 flush
  - 等待全局静稳
- `Drop`
  - 设置 `stop_requested`
  - 唤醒所有等待者和 worker
  - 等 worker 退出并 `join`

`Drop / stop` 不保证 resident dirty、flush pending 全部写完远端。

## 诊断只读快照

`Cache::diagnostic_handle()` 提供弱引用、非阻塞的数字观测面。

当前快照覆盖：

- cache 是否存活、主 state 是否可立即取得
- dirty block 数
- flush pending / inflight 的范围数和字节数
- flush pending 字节上限、最老 pending 年龄、到期范围数
- force-flush 与 stop 状态
- exec/send 队列深度及最老 job 年龄
- `HeavyIoGate` 的 global/right 在途许可数

计数语义：

- `dirty_block_count` 按 `block_index` 去重，统计 resident 脏块和 flush 覆盖块的并集。
- `flush_inflight_range_count` 只是发送中的范围数，不产生新脏数据，单独为真时不点亮 busy；
  `CacheActivitySnapshot::is_busy()` 只看 `dirty_block_count > 0`。

主 state、job queue 和 `HeavyIoGate` 只允许 `try_lock`；锁竞争时对应 `available`
字段为 false。诊断不得等待 condvar、执行 right I/O 或改变 worker 唤醒。

## 一致性语义

固定前提：

- 写端唯一

语义：

- `write_locked()` 成功只表示本地 cache 已接受。
- resident dirty、flush pending/inflight 都不是 crash-safe。
- 远端写只有一个出口：flush send worker。
- 与 inflight 范围重叠的提交在前台等待；该范围 ack 或被 requeue 后提交才继续，
  同一时刻不会有两个重叠范围都在发送。
- 读优先左侧，pending/inflight 数据直接返回。
- 接入方不能一边走 `Cache`，一边绕过 cache 直接改右侧介质。

## 后续性能回归

见 [性能指标](./perf.md)。
