# cache 瞬时 CPU 压力 TODO

状态：保留意见（2026-11-14）。

cache 自 alpha6.0 tag 起基本没有改动，瞬时压力问题可能当时就存在；实际使用体感
不明显，判断是 200 ms 采样窗口放大了短时叠加。A1（temp IO 并发）、B1（编码许可）、
C2（前台 worker 数）都没有稳定压低峰值，本轮暂停，`temp_io_parallelism` 保持 64，
代码无改动。恢复时从“每请求固定成本微基准”或调整验收口径开始，不再调并发旋钮。

本轮一次包含全部工作，执行时连续推进，不按子步骤停下等待确认。

## 1. 目标要求

cache 开时，缓存回填/写回和 compact 编解码叠在同一条路径上，单流瞬时 CPU 峰值过高。
本轮把峰值压下来，同时不牺牲前台延迟和 wire 收益。

验收口径固定在 vm_win11（8 逻辑核，ram:256MB，cache 开，与历史测量同机同参数）：

| 指标 | 当前 | 目标 |
| --- | --- | --- |
| 4K 随机，客户端进程峰值 | 104.9% of one core | ≤ 80% |
| 4K 随机，客户端进程平均 | 62.4% | ≤ 55% |
| 顺序写 64 MiB，客户端+storer 峰值 | 287% | ≤ 200%（口径待确认） |
| 4K 随机 IOPS | 基线 | ≥ 基线 95% |
| 4K 随机 p99 | 基线 | ≤ 基线 +10% |
| 混合负载 wire 比率 | 0.492（v3） | ≤ 0.515 |
| 客户端 WorkingSet | 117–122 MB | ≤ 122 MB |

峰值按 200 ms 采样的进程 CPU 增量折算成 `% of one core`；同时记录系统
`% Processor Time`，两项都要报告。2026-11-14 发现同一配置的 200 ms 峰值在轮间
波动 74%–120%，单轮 max 不稳定，峰值口径待确认（见 `docs/progress/2026-11-14.md`）。

## 2. 当前现状

已有数据（2026-11-12，text 类，15 s 4K 随机）：

- CPU 秒：cache 关 + 压缩关 5.98 s，cache 关 + v2 6.06 s，cache 开 + v3 9.73 s。
- 客户端平均/峰值：43.6/63.3%（cache 关压缩关）、39.6/67.2%（cache 关 v2）、
  62.4/104.9%（cache 开 v3）。
- 短阶段合计 `% of one core`：顺序写 100 / 83 / 287，顺序读 190 / 248 / 295，
  小文件读回 21 / 4 / 31（A / B / C）。
- 内存：cache 关客户端 64–69 MB，cache 开 117–122 MB；storer 压缩上下文另加 50–100 MB。
- wire：混合负载 payload/raw 为 0.483（v2）/ 0.492（v3）；cache 开的 32 KiB 块放大
  让绝对 payload 达到 0.94 GB，cache 关 + raw 是 0.61 GB。

2026-11-14 已补 **cache 开 + 压缩关**（text，单会话 5 轮，200 ms 采样）：

| 指标 | 压缩关 | v3 |
| --- | --- | --- |
| 4K 客户端 avg / peak | 62.3% / 93.5%（单轮值 62–72 / 91–105） | 65.5% / 91%（单轮 59–72 / 91–105） |
| 4K IOPS / p50 | 1574.5 / 0 | 1860 / 0 |
| 顺序写 | 1.11 s / 2.23 s CPU | 0.76 s / 2.0 s CPU |

4K 峰值主要是 cache 路径贡献，compact 份额在噪声内；顺序写在 v3 下更快。

A1（temp IO 并发 24/16）和 B1（编码许可 2）已试：A1 只降平均值、不降峰值；
B1 平均值降约 5 个百分点但 IOPS 降 8%，两项均已回退。详细数据见
`docs/progress/2026-11-14.md`。

## 3. 工作内容

按顺序执行，前一项的结论决定后一项是否做。

1. **归因测量**：cache 开 + 压缩关 vs cache 开 + v3，text / mixed / random 三类，
   顺序写、顺序读、4K 15 s、1000×4K 小文件；采 200 ms 进程 CPU、系统
   `% Processor Time`、WorkingSet。同时开环境变量门控的编解码耗时直方图，
   直接量出 compact 在窗口里的份额。
2. **A3/A4 写回平滑**：先测 `dirty_scan_interval` 批量合并（A3）和 cache worker
   线程优先级（A4）哪个对峰值更有效，只做有效的那个；两项都做时分别提交、分别测。
3. **B2 低收益 raw**：v3 的 32 KiB 桶把收益门槛从 5% 提到 10%，不到就发 raw；
   只改 v3，不动已冻结的 v2。若 wire 回退超过 5% 则回退该项。
4. **收口**：按同一矩阵复跑，填验收表；没有达到目标就保留已有效项、删除无效项，
   并在进度归档写清未达标项和原因。

A2（32 KiB → 16 KiB）本轮不做：它同时改 cache 命中率和 v3 发送单元，需要和 cache
组件单独评估，放到下一轮。B3（32 KiB 禁用 zstd-high）、C/D 层方案只在前述手段
不足时再开启。

## 4. 实现细节

**测量**

- 复用 `C:\ab\run-perf2.ps1` 的 200 ms 采样（进程 CPU 增量 + 系统
  `% Processor Time` + WorkingSet），每臂至少 5 轮取中位数，记录离散范围。
- 新增 `YUMEDISK_COMPACT_PROFILE` 门控：在客户端 `CompactContextCache::with_context`
  和服务端 `SessionDataPlane` 编码处记录每次 encode/decode 的字节数和耗时，
  按秒聚合。默认关闭，不影响生产路径。
- wire 用 `YUMEDISK_WIRE_STATS` 的 `read_payload/read_raw/write_payload/write_raw`。

**cache 旋钮**

- cache 默认值、quiesce 超时和 temp 根目录名已经收进 `cache` crate，由
  `NetworkCacheDefaults`、`NETWORK_QUIESCE_TIMEOUT`、`NETWORK_TEMP_ROOT_NAME` 统一定义；
  `rust-cli` 和 `tauri-client` 只引用这些导出，不再各写一套常量。
- 降并发先改默认值再测，确认收益后保留；回填延迟用 4K 未命中读的 p99 观察。
- 写回优先级在 cache worker 线程创建处设置（Windows `SetThreadPriority`
  `THREAD_PRIORITY_BELOW_NORMAL`），不改变前台线程优先级。

**compact 许可**

- 许可放在编码入口，客户端是 `DiskSession` 的编码路径，服务端是
  `SessionDataPlane.RoundTripContext` 的读响应编码；许可数量是唯一常量。
- 只用阻塞式获取，不在持锁状态等待网络；编码失败/回退 raw 时也要释放。
- 许可数量做成配置项，默认 2，便于复测。

**v3 收益门槛**

- 只改 `compact` 的 v3 入口和 v3 静态表使用处；`VersionV2` 的行为和冻结向量不变。
- 门槛作为 v3 策略常量，测试同时覆盖“达到 10% 压缩”“不到 10% 发 raw”“raw/solid
  不受影响”三类输入。

## 5. 测试工作

- 单元测试：编码许可的并发上限和释放、v3 收益门槛的三类输入、配置边界
  （`temp_io_parallelism` 为 0 时拒绝）。
- 回归：network-core、rust-cli、tauri-client、server 全量测试；重协商和
  pause/resume 的既有测试不能退化。
- A/B：第 1 步矩阵在每一项改动后重跑，至少 5 轮取中位数；每组记录 CPU 秒、
  峰值、系统利用率、WorkingSet、IOPS/p99、wire 四项。
- 功能核对：cache 开时写入 64 MiB 并读回哈希一致；切换压缩开关后继续读写正常。
- 收口：验收表逐项填数，未达标的项写明原因和是否回退。

## 6. 开发原则

本轮遵循 [`docs/development/development-principles.md`](../../../development/development-principles.md)，
只写落到本轮的具体约束：

- **极简核心（第 1 条）**：先做能单独验证的最小改动，一项改动一次测量；不提前做
  可切换的多套模式，方案无效直接删掉。
- **单一来源（第 3 条）**：`temp_io_parallelism` 等默认值只从 `cache` crate 的
  `NetworkCacheDefaults` 获取，两个宿主不再各写一套常量。
- **边界检查（第 4 条）**：并发数、扫描间隔、许可数量在配置入口校验，核心路径
  只处理合法值。
- **删除优先（第 6 条）**：A3/A4/B1/B2 逐项测量，没有可测收益就删除，不保留开关。
- **测试覆盖（第 7 条）**：并发许可、队列平滑、v3 门槛都要覆盖竞争和边界输入；
  改动后清理失效测试。
- **文档跟随实现（第 8 条）**：默认值、验收结果、未达标项同步到 `docs/progress/`，
  不在待办里留旧口径。
- **本轮附加约束：测量先于改动**。这条不在仓库开发原则里，是本轮的执行要求：
  每项改动前有基线、改动后有同口径复测，没有数据的优化不做。
