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

- `ro` 路径不创建 cache 状态、不启动 worker。
- `rw` 路径才接入 cache。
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

large I/O 阈值：

- `large_read_bypass_bytes == 0` 关闭 large read 旁路
- `large_write_bypass_bytes == 0` 关闭 large write 旁路
- 默认都是 `64 KiB`

flush 派发门槛只有两条：写覆盖整块、请求达到 `large_write_bypass_bytes`，都走
`Immediate`。这里刻意不再单设 `flush_immediate_bytes`——它只在这两条路径上生效，
等于把同一个门槛表达两遍。要改“多大的写不再等合并窗口”，调 `bigwrite=`。

## 默认值

`NetworkCacheDefaults` 当前默认：

| 字段 | 默认值 |
| --- | --- |
| `fifo_capacity_blocks` | `1536 * 8` |
| `lru_capacity_blocks` | `768 * 8` |
| `block_size_bytes` | `4096` |
| `dirty_scan_interval` | `50ms` |
| `flush_io_parallelism` | `64` |
| `flush_merge_ttl` | `3s` |
| `flush_pending_limit_bytes` | `64 MiB` |
| `flush_batch_max_bytes` | `4 MiB` |
| `readahead_bytes` | `32 KiB` |
| `large_read_bypass_bytes` | `64 KiB` |
| `large_write_bypass_bytes` | `64 KiB` |

## flush 资源语义

- flush pending/inflight 只保存在内存，不落文件、不使用临时目录。
- pending 与 inflight 内部都保持范围互不重叠。
- pending 与 inflight 之间也不重叠；重叠提交必须等待。
- 与 inflight 重叠的提交在 `state_changed` 上等待，ack 后继续。
- pending 合并采用“后提交覆盖先提交”，`due_at` 取范围内最早值，后写不延长。
- pending 字节超过 `flush_pending_limit_bytes` 时提交阻塞，scheduler 先发最老范围。
- 单批派发受 `flush_batch_max_bytes` 软约束；单个超大范围不拆分，
  由传输层继续按 `64 KiB` 拆帧。
- `flush_io_parallelism` 只表示 send worker 数。
- ack 立即删除范围并释放容量；ack 之后的新读 miss 走远端。
- flush 失败的范围退回 pending 并保留原 `due_at`，下一轮重试。

## 同步重 I/O 执行范围

- 前台允许做：touched 计算、resident copy/patch、flush 内存提交、
  等待 / enqueue / retry。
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
- 与 inflight 重叠的提交不会与旧范围同时在飞。
- 读优先左侧，pending/inflight 数据直接返回。
- 接入方不能一边走 `Cache`，一边绕过 cache 直接改右侧介质。

## 后续性能回归

见 [性能指标](./perf.md)。
