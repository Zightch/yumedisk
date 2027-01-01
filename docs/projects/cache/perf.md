# 性能指标

本文档定义 `cache` 组件当前使用的性能评测方式、结构性指标和回归场景。

当前范围只覆盖 `cache` 自身的结构性性能，不覆盖压缩策略、实际网络链路吞吐或跨进程端到端性能结论。日期性联调观察见 [cache 性能联调观察](../../validation/cache-perf-observations.md)。

## 定位

当前性能评测的目标是判断 `cache` 是否在连续读写场景下成为明显瓶颈。重点看三类结构性问题：

- 把本可并发推进的 miss 路径错误串行化
- 制造不必要的后端 I/O 放大
- 在写 miss 路径上引入不必要的后端补读

## 可重复的结构回归

在 `cache/` 下执行 `cargo test --release --all-features`。`cache/tests/pressure.rs` 覆盖 64 个热块的第二遍读取、128 个分散扇区在满 pending 下的四轮覆盖和最终写回量。`cache/tests/concurrency.rs` 用受控后端验证并发上限和独立读许可。它们验证 I/O 次数、字节与并发，不代表实际网络吞吐。

## 评测原则

### 先看结构性指标，再看绝对吞吐

先看：

- 并发度是否塌缩
- 后端 I/O 是否放大
- 等待时间是否被共享状态或 flush 压力吞掉

### 先做受控时延回归，再做更重的 benchmark

当前仓库已有测试座子：

- `MemoryByteIo::with_timings(...)`
- `log_snapshot()`
- `in_flight_count()`

优先在 `#[test]` 中补“受控后端时延 + 结构化统计 + 具体门槛”的回归测试。

## 评测输出

性能回归统一产出 `PerfReport`，覆盖：

- `elapsed`
- `logical_read_bytes` / `logical_write_bytes`
- `right_read_ops` / `right_write_ops`
- `right_read_bytes` / `right_write_bytes`
- `peak_right_in_flight`
- `heavy_io_gate`
- `foreground_heavy_io` / `worker_heavy_io`
- `wait_block_local_count/time`
- `wait_resident_admission_count/time`

用途：

- `right_*` 判断后端放大和并发度
- `foreground_heavy_io` / `worker_heavy_io` 判断重 I/O 落在前台还是 worker
- `heavy_io_gate` 判断 共享 I/O 预算是否被打穿
- `wait_*` 判断前台是否被块级或 admission 等待拖慢

flush 相关观测走 `CacheDiagnosticSnapshot`：

- `flush_pending_range_count` / `flush_pending_bytes`
- `flush_inflight_range_count` / `flush_inflight_bytes`
- `flush_pending_limit_bytes` / `flush_due_range_count` / `flush_oldest_pending_age_micros`
- `dirty_block_count`

## 核心指标

### 热读收益

场景：

- 先顺序读一遍，把一段数据读热
- 再对同一段数据做第二遍顺序读

关注点：

- 第二遍 `right_read_ops == 0`
- 第二遍耗时显著低于第一遍

参考门槛：

- `hot_pass_elapsed < cold_pass_elapsed / 5`

### 冷读并发度

场景：

- 多线程并发读取不同冷块
- 右侧 `read_delay` 为固定非零值

关注点：

- `peak_right_in_flight`
- `effective_parallelism = (right_read_ops * read_delay) / elapsed`

参考门槛：

- `peak_right_in_flight >= 4`
- `effective_parallelism >= 3`

### 整块写放大率

场景：

- 连续整块写，请求与 `block_size` 对齐

关注点：

- `right_read_ops == 0`
- `right_write_bytes / logical_write_bytes`

参考门槛：

- `right_write_bytes / logical_write_bytes <= 1.05`

### 小写冷块补读收敛

场景：

- 大量 partial-block 小写
- 多次命中同一批冷块

关注点：

- `right_read_ops <= unique_touched_blocks`
- `right_read_bytes <= unique_touched_blocks * block_size`

### flush 压力下的前台影响

场景：

- resident 很小
- 连续脏写制造 flush 压力
- 并发穿插 resident hit 读写

关注点：

- `flush_inflight_range_count`
- `flush_pending_range_count`
- resident hit 请求耗时
- `wait_*`

参考门槛：

- 常规配置下，前台不应出现长时间 inflight 等待
- 压力配置下，resident hit 不应明显退化
- 前向写流中，`right_read_bytes` 应尽量保持 `0`

### readahead 与 large I/O 旁路

关注点：

- 连续 4 KiB 读的 `right_read_ops` 是否按窗口收敛
- large read 是否只产生一次 `right.read_at`
- large write 是否不产生 resident 状态
- 旁路后 cache 命中率是否保持稳定

## 回归场景

### P0. 热读收益

验证命中后是否脱离右侧。

### P1. 并发冷读并行度

验证冷读 miss 是否在左侧被显著串行化。

### P2. 整块写放大率

验证整块写是否仍存在后端补读。

### P3. 小写冷块补读收敛

验证 partial-block 写的补读是否按块收敛。

### P4. flush 压力下的前台影响

验证 flush 范围排队和 send worker 推进是否拖住前台。

### P5. 多飞 flush 并发

验证 send worker 能否把 inflight ranges 并发发往右侧。

### P6. `flushio=64 / 4` 压力对比

验证 `flush_io_parallelism` 只影响 send 路径，且 `HeavyIoGate` 能把重 I/O 峰值压在预算内。

### P7. readahead / 旁路

验证连续读预取、large read/write 旁路和 LRU 污染情况。

## 验收原则

1. 能复现并量化当前性能瓶颈。
2. 能区分问题来自前台串行、右侧补读还是 flush 压力。
3. 能区分前台跨度读、旁路读与 worker 的同步 I/O，并验证它们共享预算。
4. 能为后续优化提供可重复的回归门槛。

## 当前不纳入范围

- 压缩策略评测
- 网络抓包吞吐
- 文件系统层面的访问模式识别
- 跨进程、跨机器的端到端性能结论
- benchmark 框架选型本身

## 当前结论

持续盯住四类结构性指标：

- 并发度：冷 miss 是否还能把后端并发跑起来
- 放大率：整块写是否仍存在后端补读
- 等待占比：flush inflight 和通用等待是否吞前台时间
- 执行入口：同步重 I/O 是否已经留在 worker 执行层
