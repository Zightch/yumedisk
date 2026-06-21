# cache 重构前性能基线

## 1. 目的

- 在按 `cache-foreground-heavy-io-v1.md` 的方向重构前，先把当前代码的性能基线固定下来。
- 这份记录只作为“重构前对照样本”，后续重构完成后按同一口径再跑一版，对比是否真的收住了问题。

## 2. 本轮补充的测试能力

本轮不是只补一个新的耗时测试，而是先把“重 I/O 是谁在做”收成可观测指标。

当前 `PerfReport` 已新增：

- `foreground_heavy_io`
- `worker_heavy_io`

两者都会分别统计：

- `TempRead`
- `TempWrite`
- `TempDelete`
- `RightRead`
- `RightWrite`

以及对应的：

- `ops`
- `bytes`
- `time`

这样后续看性能问题时，不只是看“慢不慢”，还可以直接看：

- 慢的是前台还是 worker
- 前台是否还在直接做 `temp` 重落盘
- 前台是否还在直接做右侧同步 I/O

另外本轮新增了一个专门的基线场景：

- `perf_p6_tempio64_pressure_baseline`

它当前的作用是：

- 在组件层明确观察 `temp_slots=64`、`temp_io_parallelism=64` 压力下，重 I/O 实际落在谁身上

它当前还不是完整的“整机卡顿复现门槛”。它的第一职责是先把根因收成稳定指标。

## 3. 本次跑分信息

- 日期：`2026-06-21`
- 代码基线：`63de238`
- 命令：`cargo test cache_perf_tests -- --nocapture`

## 4. 当前基线分数

### 4.1 汇总

| 场景 | 耗时 | 关键结果 |
| --- | ---: | --- |
| `P0 cold` | `101.2883ms` | `right_read_ops=4`，冷读正常触发后端读取 |
| `P0 hot` | `27.6us` | `right_read_ops=0`，`temp_* = 0`，热读收益正常 |
| `P1 cold read parallel` | `41.8222ms` | `peak_right_in_flight=8`，冷读并发未塌缩 |
| `P2 full-block cold write` | `9.4787ms` | `right_read_ops=0`，整块冷写已避免远端补读 |
| `P3 partial write coalesce` | `7.1683ms` | `right_read_ops=3`，按 `unique block` 收敛 |
| `P4 temp pressure resident hit` | `15.4511ms` | `wait_temp_slot_count=1`，resident hit 仍保持快速 |
| `P5 temp flush concurrency` | `122.4552ms` | `peak_temp_in_flight=4`，符合当前 `temp_io_parallelism=4` |
| `P6 pressure` | `68.8331ms` | `peak_temp_in_flight=64`，`temp_write_ops=64` |
| `P6 cold write under pressure` | `285.4us` | 本轮未观察到额外右侧或 `temp` I/O |
| `P6 hot hit under pressure` | `361.1us` | `right_* = 0`，`temp_* = 0` |

### 4.2 关键细项

#### `P1 cold read parallel`

- `peak_right_in_flight=8`
- `foreground_heavy_io.right_read_ops=8`
- `worker_heavy_io.total_time=0`

这说明当前冷读 miss 路径仍是前台同步发起右侧读取，但并发度本身没有塌。

#### `P2 full-block cold write`

- `right_read_ops=0`
- `right_read_bytes=0`
- `right_write_bytes=16384`
- `foreground_heavy_io.temp_write_ops=2`
- `worker_heavy_io.temp_write_ops=2`

这说明当前整块冷写在“避免远端补读”这一点上已经成立，但 `temp` 写入还没有完全从前台移走。

#### `P4 temp pressure resident hit`

- `wait_temp_slot_count=1`
- `wait_temp_slot_time=10.58ms`
- `foreground_heavy_io.temp_write_ops=1`
- `foreground_heavy_io.right_read_ops=1`
- `worker_heavy_io.total_time=0`

这说明当前 `temp` 槽位压力场景里，前台仍然会直接承担重 I/O。

#### `P5 temp flush concurrency`

- `peak_temp_in_flight=4`
- `peak_right_in_flight=4`
- `foreground_heavy_io.temp_write_ops=8`
- `foreground_heavy_io.temp_write_time=19.0105ms`
- `worker_heavy_io.right_write_ops=8`
- `worker_heavy_io.right_write_time=403.6736ms`

这说明当前 flush 并发口径本身是成立的，但上游 `temp` 写入仍有明显前台参与。

#### `P6 pressure`

- `peak_temp_in_flight=64`
- `peak_temp_live=64`
- `temp_write_ops=64`
- `temp_write_bytes=262144`
- `foreground_heavy_io.temp_write_ops=64`
- `foreground_heavy_io.temp_write_time=3.6103257s`
- `worker_heavy_io.total_time=0`

这是本轮最重要的基线结果。

它说明在 `64` 并发压力下，当前大量 `temp` 重写入不是由后台 worker 吃掉，而是直接落在前台路径上。

也就是说，这个测试已经能稳定捕捉到当前结构性问题：

- 压力一高，前台直接执行大量 `temp` 重 I/O

这正是后续重构要优先消掉的对象。

## 5. 当前结论

当前代码的性能状态可以先收成三句话：

1. 读路径基础能力还在，`P0/P1` 没有显示明显退化。
2. 整块冷写避免远端补读这一点已经成立，`P2` 不是当前主要矛盾。
3. 当前最需要盯住的是：高压下前台仍在直接做大量 `temp` 重 I/O，`P6` 已经把这个问题稳定量化出来了。

## 6. 当前边界

这版基线已经足够作为“重构前后第一道对照门槛”，但要明确它的边界：

- 它当前更偏组件层结构观测
- 它还不是完整的整机卡顿复现器
- 它已经可以稳定回答“高压下重 I/O 到底落在前台还是 worker”

因此后续重构至少要满足：

- `P6` 同类压力下，前台 `temp` 重 I/O 显著下降
- worker 侧承担主要 `temp` / `right` 重 I/O
- `P0-P5` 不出现明显回退
