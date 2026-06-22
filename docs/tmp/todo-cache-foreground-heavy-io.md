# cache heavy io gate todo

参考：

- 结构草案见 [cache-foreground-heavy-io-v1.md](./cache-foreground-heavy-io-v1.md)
- 重构前性能基线见 [cache-perf-2026-06-21-pre-refactor-baseline.md](./cache-perf-2026-06-21-pre-refactor-baseline.md)
- temp send 结构 todo 见 [todo-cache-temp-send-v1.md](./todo-cache-temp-send-v1.md)
- 进度归档入口见 [docs/progress/README.md](../progress/README.md)

## 目标要求

- 在不回退当前 `temp v3 + pre_write v1` 语义的前提下，把 `cache` 中所有同步重 I/O 收进统一闸口，不再允许各条路径无限制直接发射。
- 明确收口：`tempio` 不再被当成“系统总重 I/O 并发”的代用品；真正的总并发与分类并发由统一 `HeavyIoGate` 控制。
- 保持当前 `pre_write` 已带来的顺序写收益，不因整治卡顿而回退到旧的冷写 miss 纯 `read-before-write` 路线。
- 解决当前高压下的系统级症状：
  - `tempio=64` 时整机明显卡顿
  - 部分核心内核态接近 `100%`
  - 服务端持续重发包
  - `tempio=4` 时症状显著缓和
- 保持 touched / resident / pre_write / temp catalog 的单一真状态来源，不允许跨层散装互改内部状态。
- 在组件层建立新的性能门槛，能稳定打出 `tempio=64` 与 `tempio=4` 的差异，并用它约束后续重构。

## 当前现状

- 当前 `cache` 已经完成：
  - `temp v3`
  - `pre_write v1`
  - touched / resident / pre_write / temp catalog 的结构收紧
  - `temp_slots` 与 `temp_io_parallelism` 分离
- 当前正式文档也已同步到 `pre_write` 版本，冷写 miss 先进入 `pre_write` 的行为已经不是草案，而是现状。
- 目前已确认的现象，不再只是“前台有重 I/O”这么简单，而是：
  - `tempio=64` 时，压测会出现明显整机卡顿
  - 卡顿时任务管理器可观察到部分 CPU 核心内核态接近 `100%`
  - Wireshark 可观察到服务端持续重发包
  - 同一环境下，`tempio=4` 时上述症状显著缓和
  - 内存盘测试不会复现整机卡顿，说明驱动 / `ak` / `backendRust` 主链不是首要嫌疑
- 这说明当前问题不能只理解为“逻辑等待太多”。
  - 当前正常等待路径主要是 `Condvar` 睡眠等待，不是显式用户态忙轮询
  - 更像是同步 `temp` / `right` 重 I/O 在高并发下把 Windows 内核 I/O、网络和文件路径一起压到高压区
  - 因此 `tempio=4` 的效果更像“削峰止痛”，而不是根治
- 当前已补的基线测试和记录表明：
  - `P6 pressure` 已能稳定记录 `tempio=64` 与 `tempio=4` 的组件层差异
  - 但它仍未完全等价于整机级复现器，只能作为第一道门槛
  - 现状仍需补齐“总重 I/O in-flight”和“分类重 I/O in-flight”的观测
- 当前会直接触发同步重 I/O 的入口至少包括：
  - 前台 resident dirty victim snapshot -> `temp.write_block`
  - 前台 `pre_write` 读物化 -> `right.read_at`
  - 前台 `pre_write -> temp` promote / reclaim drain -> `temp.write_block`
  - worker `temp.read_block -> right.write_at`
  - worker `temp.remove_block`
  - worker partial `pre_write drain` -> `right.read_at + temp.write_block`
- 因此当前的真实问题可以收成一句话：
  - 不是单个 `tempio` 参数太大，而是多条同步重 I/O 链共享内核资源，却没有统一总预算和分类预算。

## 工作内容

1. 先建立统一 `HeavyIoGate` 口径。
   - 所有同步重 I/O 发射点都必须先经过同一个闸口 API。
   - 这层闸口至少要覆盖：
     - `temp.write_block`
     - `temp.read_block`
     - `temp.remove_block`
     - `right.read_at`
     - `right.write_at`
   - touched / resident / pre_write / temp catalog 不直接知道预算细节；它们只表达“要做什么”，不负责“是否还能继续发重 I/O”。

2. 明确预算模型。
   - 第一版至少建立两层预算：
     - `global_heavy_io_parallelism`
     - 分类预算
   - 分类预算第一优先级按资源面拆分：
     - `temp_local_io_parallelism`
     - `right_io_parallelism`
   - 如果第一版验证需要更细，再继续拆：
     - `right_read_parallelism`
     - `right_write_parallelism`
   - 本轮重点不是先把所有配置公开，而是先把内部预算结构收干净、测稳定。

3. 明确“按阶段拿票”的执行规则。
   - 一个复合链路不能一路持有同一张票跑完全程。
   - 例如 `temp flush` 应拆成：
     - `temp.read`
     - 释放 `temp` 票
     - `right.write`
   - partial `pre_write drain` 也应拆成：
     - `right.read`
     - overlay
     - `temp.write`
   - 这样避免长链条占满预算，也避免“少数慢请求长期卡死全局票”。

4. 继续收紧前台与 worker 的执行边界。
   - 本轮目标仍然是：
     - 前台只负责裁决、预留、排队、等待、重判
     - worker 负责锁外执行重 I/O
   - 但本轮的核心新增要求是：
     - 不论前台还是 worker，只要发同步重 I/O，都必须经过统一 `HeavyIoGate`
   - 最终完成态不保留“前台可绕过 gate 直发重 I/O”的后门。

5. 把当前散在各处分支里的重 I/O 入口收成统一 job / execution 模型。
   - 至少覆盖：
     - resident dirty victim snapshot -> temp
     - `Alive temp` flush -> right
     - retired temp delete
     - `pre_write` partial materialize -> resident
     - `pre_write` full promote -> temp
     - `pre_write` partial drain -> temp
   - job 只描述动作、块、阶段、所需预算类型。
   - completion 只负责把执行结果回交 `transitions`，不在 worker 中散装互改多层状态。

6. 重建 orchestration 内的职责层次。
   - 底层最小能力：
     - job kind
     - queue
     - heavy io gate / budget
     - completion / result
   - 中层协作与适配：
     - planning
     - transitions
   - 上层业务编排与对外接口：
     - foreground
     - producer worker
     - send worker
   - 不保留“旧前台直接 I/O 路径 + 新 gate/job 路径”双轨并存。

7. 明确 worker 推进口径。
   - worker 仍然只在锁外执行重 I/O，完成后把结果交回 transition 提交。
   - worker 保持当前统一结构：
     - 一次唤醒推进当前可做事项
     - 内部资源不满足时直接跳过本轮，不原地阻塞
   - send worker、producer worker 都不能绕开 `HeavyIoGate` 去直接扩张实际内核 I/O 并发。
   - `tempio` 在这轮之后只保留它本来的 temp send 语义，不再兼职表达系统总重 I/O 并发。

8. 补齐测试和验收门槛。
   - 保留并扩展当前 `foreground_heavy_io / worker_heavy_io` 观测。
   - 新增或明确记录：
     - `global heavy io in-flight peak`
     - `temp heavy io in-flight peak`
     - `right heavy io in-flight peak`
     - 前台与 worker 的分类等待时间
   - 以 `perf_p6_tempio64_pressure_baseline` 为第一道门槛，并固定双档复测：
     - `tempio=64`
     - `tempio=4`
   - 验收至少包括：
     - `tempio=64` 下不再出现当前级别的整机卡顿
     - 内核态异常打满迹象显著缓解
     - 服务端持续重传显著缓解
     - `P0-P5` 不出现明显回退
     - 顺序写收益不回退
     - 现有功能测试继续通过

9. 完成后同步正式文档和归档。
   - 更新 `docs/projects/cache/` 中与执行边界、阻塞链、运行约束、重 I/O 预算有关的正式文档。
   - `cache SDK` 只同步对外真实配置和行为，不保留中间态描述。
   - 当前 todo 只保留未完成项，完成内容归档到 `docs/progress/`。

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮重点遵守开发原则第 5 条：不是在 `foreground.rs` / `worker.rs` 上继续堆分支，而是把 heavy io gate、job、queue、budget、planning、transitions、worker 分层拆开。
- 不做补丁式接入，不保留“前台直接 I/O”或“绕过 gate 直发重 I/O”作为兼容后门；一旦新结构接管，就删除旧入口。
- 单一真实来源必须保持：
  - resident 只维护 resident
  - `pre_write` 只维护 `pre_write`
  - temp catalog 只维护 temp lifecycle
  - orchestration 只做跨层编排与提交
- 边界闸口必须唯一：
  - 前台只在 orchestration 边界裁决
  - worker 只在 job 执行边界做 I/O
  - 同步重 I/O 只在 `HeavyIoGate` 边界申请并发预算
  - completion 只在 transitions 边界提交跨层状态迁移
- 锁内只做状态快照、reservation、waiter 和迁移裁决；锁外执行全部 `temp/right` 重 I/O。
- 不允许把 `tempio` 继续当成“系统总重 I/O 预算”使用；它只能描述 temp send 这一侧的并发目标。
- 不允许在一个复合链路中长期持有多类预算票，必须按阶段获取和释放，避免预算被长链条绑死。
- 测试必须跟随本轮风险窗口更新，重构后不得只看“能跑通”，必须回看前台/worker 重 I/O 分布、总重 I/O 峰值和 `tempio=64` 下的系统级症状是否按目标收住。
- 文档必须跟随实现，正式文档只描述重构完成后的唯一口径，不保留历史双轨描述。
