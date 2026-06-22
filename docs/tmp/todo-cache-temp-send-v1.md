# cache temp send v1 todo

参考：

- 当前草案见 [cache-temp-send-v1.md](./cache-temp-send-v1.md)
- 进度归档入口见 [docs/progress/README.md](../progress/README.md)

## 目标要求

- 在不破坏当前 `temp v3 + pre_write v1` 一致性语义的前提下，同时解决两类结构问题：
  - temp send 没有保持纯 temp 路径
  - `pre_write + orchestration` 相对 `29c74287` 引入了额外串行点和前台重 I/O
- 明确收口：`tempio` 不再表示“混合 worker 总并发”，而表示“temp send 并发”。
- 恢复 `29c74287` 已具备的 temp 并发消费能力，目标口径是 `tempio=64` 时可并发抢占 `Alive temp` 并尽快发往右侧。
- 在不回退当前 cold write / `pre_write` 语义的前提下，尽量恢复旧版已有的并发承载力，减少由于 orchestration 和 `pre_write` 带来的系统级卡顿放大。
- 保持当前并发安全边界：
  - 同块 snapshot / install / reservation 仍然串行
  - 不因为恢复 send 并发而引入数据不一致
  - 不把 temp send 重新耦合回前台读写主链
- 明确拆开当前“temp 生产 / temp 消费 / delete 收尾”的职责和预算边界，避免继续共用一套 worker 口径。
- 明确识别并收掉当前实现里那些不属于必要一致性边界、却把原本可并行路径收成串行的结构退化点。

## 当前现状

- 当前实现的主要问题，不是 temp 一致性语义本身，而是和 `29c74287` 相比：
  - 新增了 `pre_write`
  - 新增了更多前台同步点
  - 把 temp 生产、temp 消费和 delete 收尾混进了同一套 worker / 预算口径
- 联调和压力观察已经确认：
  - `tempio=64` 时系统会明显卡顿
  - `tempio=4` 时问题显著缓和
  - 这说明当前结构在高并发下会把本来应解耦的路径互相拖住
  - 该问题在 `29c74287` 不存在，是在引入 `orchestration` 与 `pre_write` 之后才出现
  - 因此本轮要把“新增调度层、等待链和唤醒链是否放大了系统开销”作为主问题，而不是默认归因于 temp send 本身
  - 压力测试时还观察到部分 CPU 核心出现内核态接近 `100%` 的持续占用
  - 这说明问题不只是“请求变慢”，还可能包含阻塞链放大后的内核侧忙等 / 高频唤醒 / 同步往返放大
  - 因此本轮不能只看吞吐和平均延迟，还要把“阻塞路径是否真正让出处理器”作为结构验收点
- 当前组件层 `P6` 性能测试没有把这次 cache 问题真正打出来。
  - 现有 `P6` 更偏向证明：
    - worker 已经接手 temp write
    - temp 压力和热命中读的基本计数器能形成
  - 但它没有有效覆盖：
    - `pre_write` partial 路径
    - 读 miss 命中 partial `pre_write` 的前台物化链
    - orchestration 的 queue / reservation / waiter 往返链
    - `tempio=64` 下 send 与生产侧混跑时的持续高压状态
  - 因此当前 `P6` 不能作为本轮问题的有效性能门槛，需要重设计
- 当前讨论已经确认：卡顿问题不能只归因于 temp send。
  - temp send 本身应是纯消费已有 `Alive temp` 的路径
  - 当前实现里真正可疑的还有：
    - `pre_write` 把主链拉长
    - `orchestration` 引入了更多 queue / reservation / waiter 往返
    - 前台等待 worker 完成态的同步点变多
    - worker 把 temp 生产、temp 消费和 delete 收尾混在一起
    - 阻塞链可能没有收成真正的“可睡眠等待”，而是在高压下放大成内核忙等或过密唤醒
- 当前正式讨论已经收口：
  - temp send 本身应当只和 temp 挂钩
  - 它不应承载读 miss、`pre_write` 物化、resident snapshot 形成等需求

### `29c74287` vs 当前实现矩阵

| 维度 | `29c74287` | 当前实现 | 当前问题 |
| --- | --- | --- | --- |
| 冷写 miss 主链 | `resident/temp` 都 miss 时，直接远端整块读再 patch | 先进入 `pre_write`，后续再 promote / drain / materialize | 主链更长，新增 staging、reservation 和 handoff |
| 读 miss 命中 `pre_write` | 不存在这条分支 | partial `pre_write` 命中时，前台物化整块并安装 resident | 读 miss 成本变重，前台重 I/O 增多 |
| 前台同步点 | dirty victim snapshot 由前台直接完成并继续 | dirty victim snapshot、foreground `pre_write drain` 都改成排队给 worker 再等待 | 前台更容易被 worker 完成态反向拖住 |
| worker 职责 | flush temp、delete retired temp、resident snapshot -> temp | foreground snapshot、foreground `pre_write drain`、expired `pre_write drain`、temp flush、delete、background snapshot 全混在一起 | 生产 temp、消费 temp、收尾 delete 混在同一结构里 |
| temp send 语义 | temp 一旦形成，主要进入并发消费链 | temp send 与 temp 生产共用 worker / 预算口径 | 已有 `Alive temp` 可能被别的重任务压住 |
| `tempio` 语义 | 实际承担的是 temp 侧并发推进能力 | 当前实现里既限制 send，也限制 snapshot / drain | `tempio=64` 不再等价于“64 路 send 并发” |
| 同块串行边界 | 主要集中在同块 temp/snapshot 生命周期 | 同块 `pre_write reservation`、temp install、snapshot、drain 都新增 | 同块串行点变多，且更容易外溢出跨块拖累 |
| 跨块并发承载 | temp 一旦存在，可被多 worker 并发消费 | foreground job 优先级、共享预算和 worker 混合任务会影响别块 send | 原本可并行的 temp send 被结构性串慢 |
| 重 I/O 位置 | 前台路径更直，worker 更偏向消费已有 temp | 当前既有前台 `pre_write` 物化，也有 worker 混合重任务 | 读写主链和 temp send 的边界被拉混 |
| orchestration 结构 | 前台裁决和 worker 推进关系更直接 | 当前前台通过 queue / reservation / waiters 和 worker 完成态形成更多往返 | 结构更重，更容易把块间压力传导成全局卡顿 |

- 因此，当前真正要解决的不是“线程数不够”，而是：
  - 哪些原本可并行的路径被额外串行化了
  - 哪些本来不该在前台的重 I/O 又回到了前台
  - 哪些 worker 任务本来应该解耦，却仍被混在同一预算口里
  - 哪些 orchestration / `pre_write` 结构口径本来不是必要一致性边界，却在当前实现里放大成系统级卡顿

## 工作内容

1. 明确 temp send 的正式执行边界。
   - send 线程只负责：
     - 选取 `Alive temp`
     - `temp.read`
     - `right.write_at`
     - ACK 后 retire 到 `DeadPendingDelete`
   - send 线程不负责：
     - `pre_write` 物化
     - resident snapshot 形成
     - 前台读 miss / 写 miss
     - temp delete 收尾

2. 拆开 temp 生产、temp 消费和 delete 收尾职责。
   - temp 生产侧至少包括：
     - resident dirty snapshot -> temp
     - foreground dirty victim snapshot -> temp
     - foreground `pre_write drain -> temp`
     - expired `pre_write drain -> temp`
   - temp 消费侧固定为：
     - `Alive temp -> right`
   - temp delete 收尾固定为：
     - `DeadPendingDelete` 且无 reader / active op 后再删

3. 把 `tempio` 收成 send-only 语义。
   - `tempio` 表示 send 并发，不再和 snapshot / drain 共用。
   - send 线程直接按 `tempio` 数量启动。
   - `tempio=64` 的目标口径是：
     - 64 路 send worker 共享 `Alive temp` 集合
     - 谁抢到可发送块，谁立刻发

4. 逐条排查并收掉当前实现里相对 `29c74287` 的 orchestration / `pre_write` 结构退化点。
   - 重点排查：
     - 读 miss 命中 partial `pre_write` 的前台物化链
     - foreground snapshot / foreground `pre_write drain` 的等待链
     - 共享 worker / 共享预算导致的 send 饥饿
     - 同块串行边界是否外溢成跨块拖累
     - orchestration 的 queue / reservation / waiter 设计里，哪些点把原本可并行路径拉成了更重的往返链
     - 哪些阻塞路径表面上在“等待”，但实际上把请求链放大成持续唤醒、重试回环或内核忙等
   - 对每一类点明确：
     - 是否属于必要一致性边界
     - 若不是，如何改回并行推进

5. 重建 worker 调度和 orchestration 口径。
   - send worker 与 temp 生产 worker 分开。
   - send worker 只关心 `Alive temp`。
   - 生产侧 worker 继续负责 snapshot / drain。
   - delete 收尾单独处理，不再挤占 send 并发。
   - 前台只保留必要的同块一致性等待，不再承载可下沉的重 I/O 或多余的 worker 往返同步。

6. 补测试和验收门槛。
   - 组件层至少新增或重设计：
     - `tempio=64` send 并发下的稳定性门槛
     - send 与 snapshot / drain 解耦后的观测项
     - 能真实打出 `pre_write + orchestration` 结构问题的持续高压测试
   - 当前 `P6` 需要重设计，不再只看：
     - `peak_temp_in_flight`
     - worker 是否接手 temp write
     - 热命中读是否仍能命中 resident
   - 新版性能门槛至少要覆盖：
     - 持续 temp backlog 下的 send 前进能力
     - partial `pre_write` 压力下的前台冷读/冷写延迟
     - send、snapshot、drain 混跑时是否出现结构性拖慢
     - `tempio=64` 与 `tempio=4` 双档对比下，阻塞链是否出现异常 CPU 放大迹象
   - 验收至少包括：
     - `tempio=64` 下不再出现当前级别的系统卡顿
     - 已有 `Alive temp` 能持续被并发 send 消费
     - 现有一致性语义和功能测试不回退
     - 阻塞等待路径不再放大成明显的内核态打满现象

7. 完成后同步正式文档和归档。
   - 更新 `docs/projects/cache/` 中与 worker 职责、temp send 语义、运行约束有关的正式文档。
   - 当前 todo 只保留未完成项，完成内容归档到 `docs/progress/`。

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮重点不是继续加参数或堆条件分支，而是把职责重新拆干净：
  - temp 生产
  - temp 消费
  - temp delete 收尾
- 本轮同样要严格区分：
  - 必要一致性边界
  - 结构性退化点
  - 不允许把“当前已经这样实现了”当成边界本身
- 不保留“旧混合 worker + 新 send worker”双轨长期共存；一旦新结构接管，就删除旧耦合口径。
- 同块串行边界必须保留，但不能扩散成跨块并发拖累。
- 锁内只做状态裁决、reservation、waiter 和完成态提交；锁外执行全部 `temp/right` 重 I/O。
- send worker 不允许反向承载前台需求；前台读写路径不允许借 send 线程执行非 send 任务。
- 测试必须围绕本轮核心风险更新，不能只验证“功能还能跑通”，还要验证：
  - `tempio=64` 的 send-only 语义是否真的成立
  - 当前相对 `29c74287` 的结构性退化点是否被收掉
- 文档必须跟随实现，正式文档只描述唯一口径，不保留混合预算和双轨职责的历史描述。
