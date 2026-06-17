# cache 性能评测草案

> 当前重点已收窄：
>
> - temp 相关性能回归已完成，且 temp v3 没有打坏现有并发推进
> - 后续性能优化重点转到 `cold-chain`
> - 其中优先级最高的是 `cold write miss`

## 0. 背景

当前 `cache` 组件在带缓存后的连续读写场景里，表现出明显的性能下降。

结合当前代码，剩余最值得怀疑的点不是压缩，也不是 temp，而是 `cold-chain` 尚未独立后的前台 miss 路径：

- 左侧前台裁决依赖共享状态，存在明显串行化倾向
- 大请求按 touched block 逐块处理，缺少更强的前台并发推进能力
- `write miss` 当前仍走 `read-before-write`
- 顺序 full-block / partial sequential write 仍没有单独旁路
- temp 压力仍然值得观测，但它已经不是当前主问题

因此，这一轮不应先做“单个吞吐数字”的普通 benchmark，而应优先补一组能回答结构性瓶颈问题的性能评测。

## 1. 本草案目标

本草案只回答一个问题：

`cache` 要达到什么性能指标，才可以认为它不会成为上层连续读写的明显瓶颈。

这里的“不会成为瓶颈”不是指绝对吞吐达到某个机器相关数字，而是指：

- 不把本来可以并发推进的请求错误串行化
- 不制造不必要的后端放大
- 不在 cold write miss 路径上引入不必要的 remote read 放大

## 2. 评测原则

### 2.1 先看结构性指标，再看绝对吞吐

当前最关键的不是先看 `MB/s`，而是先看：

- 并发度是否塌缩
- 后端 IO 是否放大
- temp 等待是否吞掉前台时间

如果这三项不过关，绝对吞吐数字即使偶然好看，也不说明问题已经解决。

### 2.2 先做受控时延性能回归，再决定是否补 benchmark 框架

当前仓库里没有现成的 benchmark 框架，`cache` 现有测试座子已经具备这些基础：

- `MemoryAtIo::with_timings(...)`
- `log_snapshot()`
- `in_flight_count()`

因此建议第一步先在 `#[test]` 中补“受控后端时延 + 结构化统计 + 断言门槛”的性能回归测试。

这一阶段先不急着引入 `criterion`。

## 3. 建议新增的评测输出

当前测试座子里已经有一个仅用于测试/评测的 `PerfReport`，至少覆盖以下字段：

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
- `wait_generic_count`
- `wait_temp_slot_count`
- `wait_generic_time`
- `wait_temp_slot_time`

其中：

- `right_*` 主要看后端放大和并发度
- `temp_*` 主要看 spill / flush 成本
- `wait_*` 主要看前台是否因为共享状态和 temp 压力被拖住

## 4. 判断 cache 不再成为瓶颈的核心指标

下面这些不是“理想值”，而是建议先收的首轮门槛口径。

### 4.1 热读必须真正脱离右侧

场景：

- 先顺序读一遍，把一段数据读热
- 再对同一段数据做第二遍顺序读

建议门槛：

- 第二遍 `right_read_ops == 0`
- 第二遍 `temp_read_ops == 0`
- 第二遍 `temp_write_ops == 0`
- 第二遍耗时显著小于第一遍
- 初步建议：`hot_pass_elapsed < cold_pass_elapsed / 5`

这条不过，说明最基本的命中收益都没有建立起来。

### 4.2 冷读并发不能在左侧塌成单路

场景：

- 多线程
- 每个线程读取不同冷块
- 右侧 `read_delay` 设成固定非零值，用于放大串并差异

建议门槛：

- `peak_right_in_flight >= 4`（以 8 线程场景为起点）
- 定义 `effective_parallelism = (right_read_ops * read_delay) / elapsed`
- 初步建议：`effective_parallelism >= 3`

如果这里长期接近 `1`，基本可以确认前台 miss 路径被明显串行化。

### 4.3 整块对齐冷写不允许走 read-before-write

场景：

- 连续整块写
- 写请求与 `block_size` 对齐
- 写长度覆盖整块
- 初始状态为冷块

建议门槛：

- `right_read_ops == 0`
- `right_read_bytes == 0`
- `temp_read_ops == 0`
- `right_write_bytes` 应与 `logical_write_bytes` 接近
- 初步建议：`right_write_bytes / logical_write_bytes <= 1.05`

这一条是连续写性能的核心门槛。

如果整块冷写仍然先去右侧读整块，再本地 patch，那么 cache 会天然成为大写流的瓶颈。

### 4.4 小写冷块补读必须按块收敛，不能按请求放大

场景：

- 大量 partial-block 小写
- 多次命中同一批冷块

建议门槛：

- `right_read_ops <= unique_touched_blocks`
- `right_read_bytes <= unique_touched_blocks * block_size`

这条不是要求 partial write 不补读，而是要求补读按块收敛，而不是按请求重复补读。

### 4.5 temp 压力不能把前台 hit 拖慢

场景：

- resident 很小
- temp 很小
- 连续脏写制造 spill 压力
- 并发穿插 resident hit 读写

建议门槛：

- 正常配置下：`wait_temp_slot_count` 应接近 `0`
- 压测配置下：即使存在 `wait_temp_slot`，resident hit 请求也应继续快速完成
- 前向写流中：`temp_read_bytes` 应尽量保持 `0`

如果 temp 压力一上来，连 resident hit 都被明显拖慢，就说明 cache 已经把前台路径绑死。

## 5. 建议测试场景

建议先收 5 个性能回归场景。

### P0. 热读收益

目的：

- 验证命中后是否真正脱离右侧和 temp

重点观测：

- 第二遍 `right_*`
- 第二遍 `temp_*`
- 第一遍 / 第二遍耗时比

### P1. 并发冷读并行度

目的：

- 验证冷读 miss 是否被左侧显著串死

重点观测：

- `peak_right_in_flight`
- `effective_parallelism`
- `elapsed`

### P2. 整块冷写放大率

目的：

- 验证整块对齐写是否仍存在 `read-before-write`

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

### P4. temp 压力下的前台影响

目的：

- 验证 temp 槽位压力和 worker 单条推进是否拖住前台

重点观测：

- `wait_temp_slot_count`
- `wait_temp_slot_time`
- resident hit 请求耗时
- `temp_read_*` / `temp_write_*`

## 6. 测试座子建议补点

为了支撑上述评测，建议只增加 test-only / benchmark-only 的观测能力，不改正式行为语义。

### 6.1 右侧统计

右侧 `AtIo` 现有基础基本够用：

- `log_snapshot()`
- `in_flight_count()`
- `IoTimings`

建议在评测辅助里补聚合逻辑，不必先改 `MemoryAtIo` 主结构。

### 6.2 temp 统计

当前 `TempStore` 已经有像右侧那样的日志和计数。

当前已覆盖的 test-only 统计包括：

- `temp write/read/delete` 次数
- `temp write/read` 字节数
- `sequence`

这样可以直接看清楚 spill / flush 到底占了多少成本。

### 6.3 wait 统计

当前 `WaitReason` 已有：

- `Generic`
- `DirtyEvictionTempSlot`
- `SpilledDirtyFlush`

当前已增加 test-only 统计：

- 每类 wait 次数
- 每类 wait 总时长

### 6.4 统一 `PerfReport`

当前已经提供一个测试辅助入口，把以下内容统一产出：

- 逻辑 IO 量
- 右侧 IO 量
- temp IO 量
- wait 量
- 总耗时
- 推导指标
  - `effective_parallelism`
  - `backend_read_amplification`
  - `backend_write_amplification`

## 7. 首轮验收口径

首轮并不要求一步到位地解决所有性能问题，但至少应做到：

1. 能稳定复现并量化当前性能瓶颈
2. 能区分是前台串行、右侧补读、还是 temp 压力造成
3. 能给后续优化提供明确的回归门槛

也就是说，第一阶段的重点是把“性能问题从感觉”收成“可重复、可定位、可回归”的测试资产。

## 8. 当前不纳入本草案的内容

本草案当前不纳入：

- 压缩策略评测
- 真实网络抓包吞吐
- 文件系统层面模式识别
- 跨进程、跨机器端到端性能结论
- 正式 benchmark 框架选型

这些内容可以在 `cache` 自身结构性指标收清后，再决定是否进入下一阶段。

## 9. 建议执行顺序

建议按以下顺序推进：

1. 先补 test-only 的 `PerfReport`
2. 再补 `temp` 和 `wait` 统计
3. 先落 P0-P4 五个性能回归场景
4. 跑出第一版基线
5. 再根据基线决定先优化哪一条

## 10. 当前结论

当前这轮最值得盯住的不是单个 `MB/s` 数字，而是三类结构性指标：

- 并发度：冷 miss 是否还能把后端并发跑起来
- 放大率：特别是整块写是否还在 `read-before-write`
- 等待占比：`temp slot` 和通用等待是否在吞前台时间

只要这三项没有收住，`cache` 就很可能继续成为连续读写路径上的主要瓶颈。
