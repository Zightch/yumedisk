# cache foreground heavy io todo

参考：

- 结构草案见 [cache-foreground-heavy-io-v1.md](./cache-foreground-heavy-io-v1.md)
- 重构前性能基线见 [cache-perf-2026-06-21-pre-refactor-baseline.md](./cache-perf-2026-06-21-pre-refactor-baseline.md)
- 进度归档入口见 [docs/progress/README.md](../progress/README.md)

## 目标要求

- 在不回退当前 `temp v3 + pre_write v1` 语义的前提下，把 `cache` 前台路径中的重 I/O 清出前台。
- 明确收口：前台只负责裁决、预留、排队、等待、重判；重 I/O 统一下沉到受控 worker。
- 保持当前 `cache` 的宽松并发能力，不因为结构收紧而把 `read hit`、`write hit`、纯内存 `pre_write` 合并写拖成串行。
- 保持 touched / resident / pre_write / temp catalog 的单一真状态来源，不允许跨层散装互改内部状态。
- 在组件层建立第一道性能门槛，确保后续重构至少能压下“前台直接执行大量 `temp` 重 I/O”这一类结构性回退。

## 当前现状

- 当前 `cache` 已经完成：
  - `temp v3`
  - `pre_write v1`
  - touched / resident / pre_write / temp catalog 的结构收紧
  - `temp_slots` 与 `temp_io_parallelism` 分离
- 当前正式文档也已同步到 `pre_write` 版本，冷写 miss 先进入 `pre_write` 的行为已经不是草案，而是现状。
- 但本轮新增的组件层性能观测已经确认一个结构性问题：
  - 高压下大量 `temp` 重 I/O 仍然落在前台路径
  - 当前 `tempio=4` 只是削峰止痛，不是根治
- 当前已补的基线测试和记录表明：
  - `P6 pressure` 下 `peak_temp_in_flight=64`
  - `foreground_heavy_io.temp_write_ops=64`
  - `worker_heavy_io.total_time=0`
  - 说明问题核心不是“worker 太多”，而是“前台仍在亲自执行重 I/O”
- 当前前台仍直接承担的重 I/O 主要集中在：
  - resident dirty victim snapshot -> `temp.write_block`
  - `pre_write` 读物化时的 `right.read_at`
  - `pre_write -> temp` promote / drain 时的 `temp.write_block`

## 工作内容

1. 先把“前台允许做什么、禁止做什么”收成正式执行边界。
   - 允许：
     - touched block 计算
     - resident hit copy / patch
     - `pre_write` 纯内存合并
     - reservation / waiter / action 裁决
     - job 排队、等待、重判
   - 禁止：
     - `temp.write_block`
     - `temp.read_block`
     - `temp.remove_block`
     - `right.read_at`
     - `right.write_at`

2. 把当前散在前台路径里的重 I/O 收成统一 job 模型。
   - 至少覆盖：
     - resident dirty victim snapshot -> temp
     - `Alive temp` flush -> right
     - retired temp delete
     - `pre_write` partial materialize -> resident
     - `pre_write` full promote -> temp
     - `pre_write` partial drain -> temp
   - 前台不再直接执行这些动作，只负责生成 job、提交 job、等待 job 完成。

3. 重建 orchestration 目录内的职责层次。
   - 底层最小能力：
     - job kind
     - queue
     - budget
     - completion/result
   - 中层协作与适配：
     - planning
     - transitions
   - 上层业务编排与对外接口：
     - foreground
     - worker
   - 不保留“旧前台直接 I/O 路径 + 新 job 路径”双轨并存。

4. 明确 worker 推进口径和预算口径。
   - worker 只在锁外执行重 I/O，完成后把结果交回 transition 提交。
   - worker 保持当前统一结构：
     - 一次唤醒推进当前可做事项
     - 内部资源不满足时直接跳过本轮，不原地阻塞
   - 第一版至少把预算语义从“前台乱入 + worker 混用”收成“worker 受控执行”。
   - 如需继续拆预算，优先明确：
     - `temp_local_io_parallelism`
     - `right_io_parallelism`
     但是否在本轮一次性落完，以重构完成度为准，不为了预留而强行加配置。

5. 补齐测试和验收门槛。
   - 保留当前已补的 `foreground_heavy_io / worker_heavy_io` 观测。
   - 以 `perf_p6_tempio64_pressure_baseline` 为第一道门槛，重构后按同口径复测。
   - 验收至少包括：
     - 前台 `temp` 重 I/O 显著下降
     - worker 承担主要 `temp/right` 重 I/O
     - `P0-P5` 不出现明显回退
     - 现有功能测试继续通过

6. 完成后同步正式文档和归档。
   - 更新 `docs/projects/cache/` 中与执行边界、阻塞链、运行约束有关的正式文档。
   - `cache SDK` 只同步对外真实配置和行为，不保留中间态描述。
   - 当前 todo 只保留未完成项，完成内容归档到 `docs/progress/`。

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮重点遵守开发原则第 5 条：不是在 `foreground.rs` / `worker.rs` 上继续堆分支，而是把 job、queue、budget、planning、transitions、worker 分层拆开。
- 不做补丁式接入，不保留“前台直接 I/O”作为兼容后门；一旦新结构接管，就删除旧入口。
- 单一真实来源必须保持：
  - resident 只维护 resident
  - `pre_write` 只维护 `pre_write`
  - temp catalog 只维护 temp lifecycle
  - orchestration 只做跨层编排与提交
- 边界闸口必须唯一：
  - 前台只在 orchestration 边界裁决
  - worker 只在 job 执行边界做 I/O
  - completion 只在 transitions 边界提交跨层状态迁移
- 锁内只做状态快照、reservation、waiter 和迁移裁决；锁外执行全部 `temp/right` 重 I/O。
- 测试必须跟随本轮风险窗口更新，重构后不得只看“能跑通”，必须回看前台/worker 重 I/O 分布是否按目标收住。
- 文档必须跟随实现，正式文档只描述重构完成后的唯一口径，不保留历史双轨描述。
