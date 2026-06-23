# 性能指标

本文档定义 `cache` 组件当前正式使用的性能评测口径、结构性指标和回归场景。

当前范围只覆盖 `cache` 自身的结构性性能，不覆盖压缩策略、真实网络链路吞吐或跨进程端到端性能结论。

2026-06-22 补充观察：

- 在 `vm_win11 + rust-cli + gateway/storer` 的端到端联调压测里，`tempio=64` 已不再复现此前的整机卡顿和内核态 `100%` 现象。
- 这条结论当前只表示“系统级卡顿症状已收住”，不等价于 `cache` 端到端性能已经完全达标。
- 正式性能验收仍以本文定义的组件层结构性指标和回归场景为准。

## 定位

`temp` 相关一致性与并发推进问题已经独立收口，因此当前性能评测的目标不再是泛化地看单个吞吐数字，而是判断 `cache` 是否在连续读写场景下成为明显瓶颈。

当前冷链写只作为后续性能观察点在本文保留轻量提示，具体跑分记录先放在 `docs/tmp/cache-perf-2026-06-17.md`。

这里的“成为瓶颈”主要指三类结构性问题：

- 把本可并发推进的 miss 路径错误串行化
- 制造不必要的后端 I/O 放大
- 在写 miss 路径上引入不必要的后端补读

## 评测原则

### 先看结构性指标，再看绝对吞吐

当前正式口径先看以下三项：

- 并发度是否塌缩
- 后端 I/O 是否放大
- 等待时间是否被共享状态或 `temp` 压力吞掉

如果这三项不过关，单个 `MB/s` 数字即使偶然较高，也不能说明结构问题已经解决。

### 先做受控时延回归，再做更重的 benchmark

当前仓库已经具备基础测试座子：

- `MemoryAtIo::with_timings(...)`
- `log_snapshot()`
- `in_flight_count()`

因此当前正式做法是优先在 `#[test]` 中补“受控后端时延 + 结构化统计 + 明确门槛”的性能回归测试，用它作为结构性优化的验收入口。

在现阶段，`criterion` 或更重的 benchmark 框架不属于正式前置条件。

## 评测输出

当前性能回归统一产出 `PerfReport`，至少覆盖以下观测字段：

- `elapsed`
- `logical_read_bytes`
- `logical_write_bytes`
- `right_read_ops`
- `right_write_ops`
- `right_read_bytes`
- `right_write_bytes`
- `temp_read_ops`
- `temp_write_ops`
- `temp_delete_ops`
- `temp_read_bytes`
- `temp_write_bytes`
- `peak_right_in_flight`
- `peak_temp_flush_in_flight`
- `peak_temp_live`
- `temp_flush_completions`
- `heavy_io_gate`
- `foreground_heavy_io`
- `worker_heavy_io`
- `wait_generic_count`
- `wait_temp_slot_count`
- `wait_generic_time`
- `wait_temp_slot_time`

这些字段的用途固定如下：

- `right_*` 用于判断后端放大和后端并发度
- `temp_*` 用于判断 spill、flush 和临时副本路径成本
- `foreground_heavy_io` / `worker_heavy_io` 用于判断同步重 I/O 到底落在前台还是 worker
- `heavy_io_gate` 用于判断 `global / temp_local / right` 预算是否被打穿
- `wait_*` 用于判断前台是否被共享状态或 `temp` 压力拖慢

当前要明确一条边界：

- `wait_temp_slot_*`
  - 主要对应 `DirtyEvictionSlotsFull`
- `wait_generic_*`
  - 当前仍是聚合项
  - 会同时吸收块级阻塞和 resident admission 阻塞

更细的等待源和阻塞链归属，当前拆在：

- [resident.md](./resident.md)
- [pre_write.md](./pre_write.md)
- [temp.md](./temp.md)
- [orchestration.md](./orchestration.md)

本文不再单独维护一张跨组件阻塞总述页。

## 核心指标

### 热读收益

场景：

- 先顺序读一遍，把一段数据读热
- 再对同一段数据做第二遍顺序读

正式关注点：

- 第二遍 `right_read_ops == 0`
- 第二遍 `temp_read_ops == 0`
- 第二遍 `temp_write_ops == 0`
- 第二遍耗时应显著低于第一遍

当前参考门槛：

- `hot_pass_elapsed < cold_pass_elapsed / 5`

如果该项不成立，说明最基本的 resident 命中收益尚未建立。

### 冷读并发度

场景：

- 多线程并发读取不同冷块
- 右侧 `read_delay` 为固定非零值，用于放大串并差异

正式关注点：

- `peak_right_in_flight`
- `effective_parallelism = (right_read_ops * read_delay) / elapsed`

当前参考门槛：

- `peak_right_in_flight >= 4`
- `effective_parallelism >= 3`

如果该项长期接近单路执行，说明前台 miss 裁决存在明显串行化。

### 整块写放大率

场景：

- 连续整块写
- 写请求与 `block_size` 对齐
- 写长度覆盖整块
- 初始状态为冷块

正式关注点：

- `right_read_ops == 0`
- `right_read_bytes == 0`
- `temp_read_ops == 0`
- `right_write_bytes` 与 `logical_write_bytes` 的比值

当前参考门槛：

- `right_write_bytes / logical_write_bytes <= 1.05`

这是连续写路径的核心指标。如果整块写仍然需要先从右侧补读整块，再在本地 patch，缓存层就会天然成为连续写路径的主要瓶颈。

### 小写冷块补读收敛

场景：

- 大量 partial-block 小写
- 多次命中同一批冷块

正式关注点：

- `right_read_ops <= unique_touched_blocks`
- `right_read_bytes <= unique_touched_blocks * block_size`

这项指标不要求 partial write 完全不补读，但要求补读按块收敛，而不是按请求重复放大。

### `temp` 压力下的前台影响

场景：

- resident 很小
- `temp` 很小
- 连续脏写制造 spill 压力
- 并发穿插 resident hit 读写

正式关注点：

- `wait_temp_slot_count`
- `wait_temp_slot_time`
- resident hit 请求耗时
- `temp_read_*` / `temp_write_*`

当前参考门槛：

- 常规配置下，`wait_temp_slot_count` 应接近 `0`
- 压力配置下，即使存在 `wait_temp_slot`，resident hit 也不应明显退化
- 前向写流中，`temp_read_bytes` 应尽量保持 `0`

如果 `temp` 压力一上来，resident hit 也被明显拖慢，说明前台路径仍被后侧状态绑定。

## 正式回归场景

当前正式维护以下 7 组性能回归场景：

### P0. 热读收益

目的：

- 验证命中后是否真正脱离右侧和 `temp`

重点观测：

- 第二遍 `right_*`
- 第二遍 `temp_*`
- 第一遍与第二遍耗时比

### P1. 并发冷读并行度

目的：

- 验证冷读 miss 是否在左侧被显著串行化

重点观测：

- `peak_right_in_flight`
- `effective_parallelism`
- `elapsed`

### P2. 整块写放大率

目的：

- 验证整块对齐写是否仍存在后端补读

重点观测：

- `right_read_ops`
- `right_read_bytes`
- `right_write_bytes / logical_write_bytes`

### P3. 小写冷块补读收敛

目的：

- 验证 partial-block 写的补读是否按块收敛

重点观测：

- `unique_touched_blocks`
- `right_read_ops`
- `right_read_bytes`

### P4. `temp` 压力下的前台影响

目的：

- 验证 `temp` 槽位压力和 worker 推进是否拖住前台

重点观测：

- `wait_temp_slot_count`
- `wait_temp_slot_time`
- resident hit 请求耗时
- `temp_read_*` / `temp_write_*`

### P5. 多飞 temp flush 并发

目的：

- 验证 send worker 能否把已有 `Alive temp` 并发发往右侧

重点观测：

- `peak_temp_flush_in_flight`
- `peak_temp_live`
- `temp_flush_completions`

### P6. `tempio=64 / 4` 压力对比

目的：

- 验证 `temp_io_parallelism` 已经收成 send-only 语义
- 验证前台重 I/O 已经下沉到 worker
- 验证 `HeavyIoGate` 仍能把同步重 I/O 峰值压在预算内

重点观测：

- `foreground_heavy_io.*`
- `worker_heavy_io.*`
- `heavy_io_gate.peak_global_in_flight`
- `heavy_io_gate.peak_right_in_flight`
- `peak_temp_flush_in_flight`

## 验收原则

当前首轮性能验收至少要求满足以下四点：

1. 能稳定复现并量化当前性能瓶颈。
2. 能区分问题来自前台串行、右侧补读还是 `temp` 压力。
3. 能证明前台路径不再直接执行 `temp/right` 同步重 I/O。
4. 能为后续优化提供明确、可重复的回归门槛。

当前阶段的重点不是一次性解决全部性能问题，而是先把“性能感觉”收成“可重复、可定位、可回归”的测试资产。

## 当前不纳入范围

本文档当前不纳入以下内容：

- 压缩策略评测
- 真实网络抓包吞吐
- 文件系统层面的访问模式识别
- 跨进程、跨机器的端到端性能结论
- benchmark 框架选型本身

这些内容应在 `cache` 自身结构性指标收清后，再决定是否进入下一阶段。

## 当前结论

当前这轮性能治理应持续盯住以下四类结构性指标：

- 并发度：冷 miss 是否还能把后端并发跑起来
- 放大率：特别是整块写是否仍存在后端补读
- 等待占比：`temp slot` 和通用等待是否在吞前台时间
- 执行边界：同步重 I/O 是否已经稳定留在 worker 执行层

在这几项收住之前，`cache` 仍可能成为连续读写路径上的主要瓶颈。

同时，2026-06-22 的最新联调结果可以先确认一条系统层结论：

- `tempio=64` 下，`vm_win11` 侧已经不再出现此前那种整机卡顿、服务器持续重传包和内核态打满的问题。

这说明“会把系统拖死”的结构性问题已经被压住；后续还需要继续区分“不卡顿”和“吞吐是否稳定达标”这两类问题。
