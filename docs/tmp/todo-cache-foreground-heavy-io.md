# cache execution orchestration rewrite todo

参考：

- 结构草案见 [cache-foreground-heavy-io-v1.md](./cache-foreground-heavy-io-v1.md)
- 重构前性能基线见 [cache-perf-2026-06-21-pre-refactor-baseline.md](./cache-perf-2026-06-21-pre-refactor-baseline.md)
- temp send 结构 todo 见 [todo-cache-temp-send-v1.md](./todo-cache-temp-send-v1.md)
- 进度归档入口见 [docs/progress/README.md](../progress/README.md)

## 目标要求

- 在不回退当前 `temp v3 + pre_write v1` 语义的前提下，完成一轮完整的 `cache execution orchestration` 重写，而不是继续在现有 `foreground / worker / right_io` 上补丁式加分支。
- 把最终口径明确收成一句话：
  - 前台只裁决、预留、排队、等待、重判
  - 同步重 I/O 全量 job 化
  - 全部同步重 I/O 只允许在 worker 执行层落地
- 保持 `HeavyIoGate` 作为同步重 I/O 的唯一预算边界，不允许任何前台路径或散装 helper 绕过它直发 `temp/right` I/O。
- 保持 touched / resident / pre_write / temp catalog 的单一真状态来源，不允许跨层直接互改内部状态。
- 把当前残留的两处结构混合一起收掉：
  - `foreground.rs` 仍然同时承担裁决和部分执行
  - `right_io.rs` 已经不只管 `right`，还混进了 `temp` 执行包装，文件语义失真
- 保持当前顺序写收益，不因这轮重写回退到旧的冷写 miss 纯 `read-before-write` 结构。
- 保持现有能力边界：
  - `tempio` 继续表达 temp send 并发目标
  - `HeavyIoGate` 继续表达系统总同步重 I/O 预算
  - `P0-P6` 继续通过，且 `P6` 仍能稳定打出 `tempio=64` 与 `tempio=4` 的差异

## 当前现状

- 当前 `cache` 已经收住的部分：
  - `temp v3`
  - `pre_write v1`
  - touched / resident / pre_write / temp catalog 的结构边界
  - `temp_slots` 与 `temp_io_parallelism` 分离
  - `HeavyIoGate` 已落地，且 `global / temp_local / right` 峰值与等待统计已进入组件测试观测
- 当前组件层门槛也已经建立：
  - `P6 pressure` 已能记录 `tempio=64` 与 `tempio=4`
  - gate 峰值已进入报告
  - 这意味着“同步重 I/O 无统一预算”这一层已经不再处于完全失控状态
- 但当前结构仍未达到最终完成态，关键问题不再是“有没有 gate”，而是“执行层是不是已经彻底收干净”。目前仍有三类混合：

### 1. 前台仍然执行重 I/O

- 当前前台并不只是裁决。
- 仍残留的典型路径包括：
  - dirty victim snapshot 的前台 `temp.write`
  - `pre_write` foreground drain 的前台 materialize + `temp.write`
  - read miss / write miss 某些路径中的前台 `right.read`、前台 `temp.read`
- 这说明当前只是“前台执行重 I/O 也经过 gate”，还不是“前台不再执行重 I/O”。
- 换句话说：
  - 当前解决了预算失控
  - 但还没有完成执行边界收口

### 2. orchestration 仍未彻底 job 化

- 当前已有 `planning / transitions / worker` 的轮廓，但执行模型仍然是半 job、半直接调用。
- 典型表现是：
  - `planning` 已经能产出 action / reservation
  - `foreground` 仍会根据 action 直接做一部分 I/O
  - `worker` 也在做另一部分 I/O
- 这使得“谁负责执行、谁只负责决策”还没有完全一眼看清。
- 当前更接近：
  - action 驱动的混合执行结构
  而不是：
  - job 驱动的纯编排结构

### 3. 执行层文件边界已经失真

- `right_io.rs` 这个名字已经不准确。
- 它现在承载的不是单纯 `right` 读写辅助，而是：
  - `right` 执行包装
  - `temp` 执行包装
  - gate 下的同步重 I/O 执行入口
- 这不影响当前功能，但会持续误导后续维护者：
  - 名字看起来像“右侧 I/O helper”
  - 实际上已经变成“通用执行包装层”
- 这类语义偏差如果不及时收，会把后续重写再次带回“名字是一个东西，职责是另一个东西”的老路。

### 4. 当前 producer / send 已拆，但执行职责还不够纯

- send worker 已经基本收成 temp send 路径。
- producer worker 也已经和 send 分离。
- 但整体执行模型还没有统一到：
  - queue -> job -> execution -> completion -> transitions
- 当前仍然能看到“由前台直接执行”和“由 worker 执行”并存的执行双轨。
- 这就是本轮要彻底重写的核心原因。

### 5. 系统级问题虽然被 gate 缓住，但结构根因还没完全清除

- 当前已确认的高压症状是：
  - `tempio=64` 时整机明显卡顿
  - 部分核心内核态接近 `100%`
  - 服务端持续重发包
  - `tempio=4` 时明显缓和
- `HeavyIoGate` 已经把“同步重 I/O 无预算”这层压住，但只要前台仍亲自参与执行，就还存在：
  - 前台等待和执行混合
  - action / reservation / waiters / execution 互相缠绕
  - 后续继续演进时重新长出散装执行入口

## 工作内容

1. 把这份 todo 收成当前唯一主线：执行层彻底重写。
   - 本轮不再把目标描述成“补一个 gate”或“再拆一点 worker”。
   - 本轮唯一主线是：
     - 前台只裁决
     - 全量 job 化
     - 重 I/O 全量下沉 worker
     - 执行层命名和目录边界一起重建

2. 重建 orchestration 的最终职责边界。
   - `planning`
     - 只做状态判定、reservation、是否等待、生成 job plan
   - `foreground`
     - 只做循环、排队、等待、唤醒后重判
   - `queue / jobs`
     - 只描述待执行动作，不承载状态真相
   - `execution`
     - 只执行同步重 I/O，并且必须经过 `HeavyIoGate`
   - `completion / transitions`
     - 只把执行结果提交回 resident / pre_write / temp catalog / waiters
   - `worker`
     - 只拉 job、执行、回交 completion

3. 把前台彻底收成“只裁决、不执行”。
   - 最终完成态下，前台允许保留的只有：
     - touched block 计算
     - resident hit copy / patch
     - `pre_write` 纯内存 merge
     - reservation / waiter / enqueue / retry
   - 最终完成态下，前台不再直接执行：
     - `temp.write_block`
     - `temp.read_block`
     - `temp.remove_block`
     - `right.read_at`
     - `right.write_at`
   - 当前残留的 `foreground` 执行入口全部改写成：
     - 生成 job
     - 入队
     - 等待同块状态推进
     - 被唤醒后重判

4. 把同步重 I/O 全量 job 化。
   - 统一 job kind，至少覆盖：
     - `SnapshotDirtyVictimToTemp`
     - `FlushAliveTempToRight`
     - `DeleteRetiredTemp`
     - `MaterializePreWriteToResident`
     - `PromoteFullPreWriteToTemp`
     - `DrainPartialPreWriteToTemp`
     - `LoadTempForResidentInstall`
     - `LoadRemoteForResidentInstall`
   - job 只描述：
     - block
     - action
     - phase
     - 所需预算类型
     - 完成后要回交的 completion 类型
   - 不允许在 `foreground` 中再保留“action 到了就顺手执行”的路径。

5. 重建 worker 执行模型。
   - send worker：
     - 只处理 `Alive temp -> right.write`
   - executor / producer worker：
     - 只处理 snapshot / materialize / drain / delete 等非 send job
   - 可以保持一个或多个 worker 的线程模型，但必须保证职责纯净，而不是继续以“现有线程名”掩盖混合职责。
   - worker 不直接散装改多层状态，只提交 completion。

6. 把 `HeavyIoGate` 继续收紧成执行层唯一闸口。
   - gate 已经落地，但当前还只是“各路径都去调用 gate”。
   - 重写完成后，gate 应只存在于执行层：
     - `foreground` 不直接知道如何做 `temp/right` I/O
     - `planning` 不直接知道 gate 细节
     - `transitions` 不直接碰 gate
   - 所有同步重 I/O 发射只能通过 execution API 进入 gate。

7. 重建执行层目录和命名。
   - 不再保留 `right_io.rs` 这种语义已经失真的名字。
   - 本轮要把它重写成更准确的执行层结构，例如：
     - `execution/mod.rs`
     - `execution/right.rs`
     - `execution/temp.rs`
     或
     - `execution.rs`
     - `execution_right.rs`
     - `execution_temp.rs`
   - 重点不是具体名字，而是：
     - 文件名必须和职责一致
     - `right` 与 `temp` 执行包装不能再借一个误导性的旧名混放

8. 保持 temp send 语义纯净。
   - `tempio` 继续只表示 send 并发。
   - send worker 不承载读 miss、`pre_write` 物化、snapshot 形成等需求。
   - delete 收尾不反向挤占 send 的推进能力。
   - 这条要求继续与 [todo-cache-temp-send-v1.md](./todo-cache-temp-send-v1.md) 对齐，但本轮执行层重写应把它真正落成代码结构，而不是只停留在 worker 线程拆分。

9. 补齐测试和验收门槛。
   - 当前已有门槛继续保留：
     - `P0-P6`
     - gate 峰值
     - `tempio=64 / 4` 双档对比
   - 本轮新增或明确收口的验收项：
     - 组件测试中，原本由前台执行的重 I/O 路径改由 worker 执行后，前台重 I/O 计数应下降到目标口径
     - `foreground_heavy_io` 最终只保留真正允许的快路径统计，不再包含同步 `temp/right` 执行
     - `MaterializePreWriteToResident`、dirty victim spill、`pre_write drain` 这些链路必须能证明已经 job 化
     - `P6` 必须继续稳定打出 `tempio=64` 与 `tempio=4` 的差异，同时 gate 峰值仍受控
     - `tempio=64` 下不再回到当前级别的整机卡顿
     - `P0-P5` 不回退

10. 完成后同步正式文档和归档。
   - 更新 `docs/projects/cache/` 中与执行边界、阻塞链、worker 职责、运行预算有关的正式文档。
   - `cache SDK` 只同步对外真实配置和行为，不保留“前台仍可能亲自执行 I/O”这类中间态描述。
   - 当前 todo 只保留未完成项；完成后把执行层重写过程归档到 `docs/progress/`。

## 开发原则约束

- 严格遵守 [development-principles.md](../development/development-principles.md) 和 [runtime-structure.md](../development/runtime-structure.md)。
- 本轮重点遵守开发原则第 5 条：直接重写执行层，不在 `foreground.rs`、`worker.rs`、`right_io.rs` 上继续叠历史逻辑。
- 不保留“旧 action 直执行 + 新 job 执行”双轨并存；一旦新结构接管，就删除旧入口。
- 不保留“名字沿用旧职责、实际内容换成新职责”的模糊结构；文件名、模块名和职责必须一致。
- 单一真状态来源必须保持：
  - resident 只维护 resident
  - `pre_write` 只维护 `pre_write`
  - temp catalog 只维护 temp lifecycle
  - orchestration 只负责跨层编排
- 同步重 I/O 的唯一边界必须保持：
  - 前台不执行同步重 I/O
  - worker 只在 execution 边界执行同步重 I/O
  - `HeavyIoGate` 只在 execution 边界申请预算
  - `transitions` 只在 completion 边界提交状态迁移
- 锁内只做状态裁决、reservation、waiter 和 completion 提交；锁外执行全部 `temp/right` 同步重 I/O。
- 不允许为了“先跑通”而在前台保留隐藏执行后门，也不允许在 helper 中偷偷直接打 `temp/right`。
- `tempio` 不允许重新膨胀成“系统总同步重 I/O 并发”的代理参数；它只能描述 temp send 并发目标。
- 测试必须跟随这轮重写一起更新，不能只验证“功能能跑通”，必须验证：
  - 前台是否已经退回纯裁决层
  - job 化是否已经覆盖关键重路径
  - `HeavyIoGate` 是否仍然是唯一预算闸口
  - `tempio=64` 下系统级症状是否按目标收住
- 文档必须跟随实现，正式文档只描述重写完成后的唯一口径，不保留旧执行双轨的历史描述。
