# todo-cache-orchestration

## 目标要求

本轮目标是根据 `docs/tmp/cache-orchestration-v1.md`，对当前 `cache` 做一次只面向现有能力的结构重构。

本轮明确不实现 `pre_write`，不调整冷写策略，不改变 temp v3 行为语义。`pre_write` 只作为后续可能接入的新层保留结构预留，不进入本轮代码。

本轮必须达成的目标：

- 保持当前 `cache` 对外行为不变。
- 把跨层状态迁移收成唯一 orchestration 提交口。
- 将当前 `cache` 明确拆成底层最小能力、中间状态协作与适配、上层编排管理三层。
- 收紧 `planner / foreground / spill / worker` 对裸 `CacheState` 的直接写访问。
- 明确左侧 `Cache` 对外接口和右侧 `AtIo` / temp backend 接口边界。
- 重构完成后，现有 temp 窗口、并发、worker、性能基线测试继续成立。

本轮完成后，外部调用方仍只依赖当前公开面：

- `Cache::new(...)`
- `read_locked(...)`
- `write_locked(...)`
- `flush_and_wait(...)`
- `wait_for_quiesce(...)`
- `activity_snapshot(...)`

## 当前现状

当前 `cache` 已经有较清楚的物理目录：

```text
cache/src/
  touched/
  resident/
  temp/
  cache/
```

其中 `touched / resident / temp` 三个底层能力相对清晰：

- `touched` 负责 touched block 计算、块布局、块内裁切和 patch 辅助。
- `resident` 负责 resident block、`2Q`、dirty ranges、pending patches、loading/ready。
- `temp` 负责 `file / memory` backend 的 `write/read/remove`。

当前主要问题集中在 `cache/src/cache/`：

- `state.rs` 同时承载 action、temp 生命周期、waiter、总运行态字段。
- `planner.rs` 不只是产生 plan，还直接 patch resident、创建 loading、淘汰 resident、写 `active_temp_ops`、迁移 `resident_temp/spilled_dirty`。
- `foreground.rs` 不只是前台循环，还直接完成 temp install、resident insert、dirty waiter release、remote load completion。
- `spill.rs` 持有一条独立的 dirty victim snapshot finalize 链。
- `worker.rs` 同时负责动作选择、执行 I/O、提交 temp lifecycle 和 resident dirty 状态。

这些问题导致当前状态迁移不是唯一真实来源：

- `resident dirty -> temp snapshot`
- `snapshot -> spilled_dirty`
- `spilled_dirty -> resident_temp`
- `Alive temp -> DeadPendingDelete`
- `DeadPendingDelete -> delete`
- `remote load -> resident ready`

这些迁移散在多个文件里，各自改一部分状态。

当前已有测试覆盖了大量行为窗口：

- same-block read/write miss 并发
- read miss / write miss temp hit
- temp ACK 前后窗口
- dirty eviction temp slot 背压
- worker flush / retry / delete
- multi-flight temp flush
- 冷读、冷写、热读性能基线

本轮重构必须以这些测试为保护网，不改变现有正式行为。

## 工作内容

### 1. 底层能力内部拆分与边界 API

#### 1.1 `touched`

当前 touched block 计算应收成 `touched/` 底层最小能力，不上升为运行时状态层。

这里使用 `touched/` 而不是 `block/`，是为了避免把它误解成“缓存块定义”或“resident block 定义”。这层实际负责的是一次请求触达哪些逻辑块，以及每个触达块内的偏移映射。

需要明确的边界：

- 输入：`offset + length + block_size`
- 输出：有序 touched block 列表
- 能力：块索引、块起点、块内范围、buffer 范围、copy/patch 辅助

允许 API：

- 当前代码中的 `TouchedLayout::touched_blocks(...)`
- 当前代码中的 `TouchedLayout::block_base(...)`
- 当前代码中的 `TouchedBlock::block_range(...)`
- 当前代码中的 `TouchedBlock::buffer_range(...)`
- 当前代码中的 `TouchedBlock::copy_from_block(...)`
- 当前代码中的 `TouchedBlock::patch_into_block(...)`

禁止职责：

- 不判断 resident/temp 命中。
- 不持有 dirty / loading / temp 状态。
- 不参与 worker 调度。
- 不提交跨层迁移。

#### 1.2 `resident`

`resident/` 保持为 resident 数据结构层。

需要明确的边界：

- 只管理 resident 内部块、队列、dirty ranges、pending patches。
- 不知道 `spilled_dirty`、`resident_temp`、`DeadPendingDelete`。
- 不直接触发 temp I/O 或 remote I/O。

允许 API 分成三类：

- 查询：`get`、`select_insert_victim`、`select_promotion_victim`、`select_snapshot_candidate`、`dirty_block_count`、`is_quiescent`
- 本层写入：`insert_ready`、`insert_loading_placeholder`、`finish_remote_load`、`abort_remote_load`
- 本层更新：`patch_ready_block`、`enqueue_pending_patch`、`clear_dirty_ranges`、`record_hit`、`evict_block`

重构要求：

- 保留这些本层原子能力。
- 不在 `resident` 内增加 temp / worker / orchestration 判断。
- 上层如果需要组合 `resident` 与 temp catalog，必须通过 orchestration transition 完成。

#### 1.3 `temp`

`temp/` 要继续拆清两层含义：

- temp backend
- temp lifecycle catalog

当前 `temp/` 目录只负责 backend。

backend 边界：

- `write_block(block_index, data)`
- `read_block(block_index, buffer)`
- `remove_block(block_index)`

backend 禁止职责：

- 不记录 `Alive / DeadPendingDelete`。
- 不记录 `spilled_dirty / resident_temp`。
- 不决定 flush / delete 时机。
- 不改 resident。

temp lifecycle catalog 不应继续散在裸 `CacheState` 字段里，应从 `state.rs` 中收成独立中间状态组件。

建议目标：

```text
cache/src/cache/state/temp_catalog.rs
```

承载当前：

- `spilled_dirty`
- `resident_temp`
- `active_temp_ops`
- `temp_installing_to_resident`

对外只暴露有语义的 catalog API，例如：

- `begin_spilled_reader(...)`
- `finish_spilled_reader(...)`
- `begin_spilled_install(...)`
- `finish_spilled_install(...)`
- `reserve_snapshot_write(...)`
- `finish_snapshot_write(...)`
- `reserve_flush(...)`
- `finish_flush_success(...)`
- `finish_flush_failure(...)`
- `reserve_delete(...)`
- `finish_delete_success(...)`
- `finish_delete_failure(...)`
- `temp_live_count(...)`
- `temp_in_flight_count(...)`

### 2. 中间状态、协作与适配

当前 `state.rs` 要拆成状态目录，先收中间层。

目标目录：

```text
cache/src/cache/state/
  mod.rs
  actions.rs
  temp_catalog.rs
  waiters.rs
```

#### 2.1 `actions.rs`

承载当前 action 和后续 completion 类型。

需要下沉：

- `ReadBlockAction`
- `WriteBlockAction`
- `PrepareInsertResult`
- `WorkerAction`
- `WaitReason`
- `TempWriteReservation`

需要新增或整理 completion 类型：

- `RemoteReadCompletion`
- `TempReadCompletion`
- `SnapshotWriteCompletion`
- `TempFlushCompletion`
- `TempDeleteCompletion`

completion 只表达 I/O 结果，不直接改状态。

#### 2.2 `temp_catalog.rs`

收 temp 生命周期真状态。

它是中间状态组件，不是 temp backend。

职责：

- 管理 `spilled_dirty`。
- 管理 `resident_temp`。
- 管理 `active_temp_ops`。
- 管理 `temp_installing_to_resident`。
- 计算 temp live / in-flight。
- 提供 reader token 和 install token。

禁止：

- 不直接调用 temp backend I/O。
- 不直接调用 resident API。
- 不直接操作 condvar。

#### 2.3 `waiters.rs`

收等待相关计数。

当前先承接：

- `foreground_dirty_eviction_waiters`

后续如有其他等待项，也统一进这里。

职责：

- begin waiter
- release waiter
- 判断是否有前台 dirty eviction waiter

禁止：

- 不直接做状态迁移。
- 不直接决定 worker action。

#### 2.4 `mod.rs`

承载总运行态。

建议命名：

- `CacheRuntimeState`

组合：

- `resident`
- `temp_catalog`
- `waiters`
- `force_flush_requested`
- `stop_requested`

对外只暴露受控方法，不再让所有模块自由写内部字段。

### 3. 上层编排管理

上层编排目标目录：

```text
cache/src/cache/orchestration/
  mod.rs
  planning.rs
  transitions.rs
  foreground.rs
  worker.rs
```

#### 3.1 `planning.rs`

只负责在锁内根据当前状态产生下一步 action。

允许：

- 读状态。
- 做准入判断。
- 预留必要 token / reservation。
- 返回 action。

禁止：

- 不执行 I/O。
- 不在这里完成跨层迁移 finalize。
- 不直接把一个层的数据移动到另一个层。

#### 3.2 `transitions.rs`

统一承接状态迁移提交。

这是本轮最重要的唯一闸口。

所有 I/O completion 必须回到这里提交，包括：

- remote read success / failure
- temp read success / failure
- dirty victim snapshot success / failure
- resident dirty snapshot success / failure
- temp flush success / failure
- temp delete success / failure

这里允许组合调用：

- resident 本层 API
- temp catalog 本层 API
- waiters 本层 API

其他模块不应绕过它直接拼跨层迁移。

#### 3.3 `foreground.rs`

只保留前台推进循环。

职责：

- 调用 planning 获取 action。
- 在锁外执行 remote/temp I/O。
- 把 completion 回交 transitions。
- 处理 wait / stop。

禁止：

- 不直接改 temp catalog。
- 不直接完成 resident-temp-spilled 多层迁移。
- 不直接散装 release waiter，除非通过 waiters/transitions API。

#### 3.4 `worker.rs`

只保留后台执行壳。

职责：

- 周期或 force flush 后请求 worker action。
- 锁外执行 temp/backend/right I/O。
- 把 completion 回交 transitions。
- 退出时响应 stop。

禁止：

- 不直接改 `resident_temp/spilled_dirty/active_temp_ops`。
- 不直接清 resident dirty。
- 不直接删除 retired 状态。

#### 3.5 `mod.rs`

作为 orchestration 总入口。

职责：

- 串联 planning / foreground / worker / transitions。
- 对 `cache/mod.rs` 暴露受控内部 API。
- 不把裸状态字段继续散给各模块。

### 4. 左右 backend / At 接口公开

#### 4.1 左侧公开接口

左侧仍由 `Cache` 对上层公开。

保持：

- `read_locked(offset, buffer)`
- `write_locked(offset, data)`
- `flush_and_wait(timeout)`
- `wait_for_quiesce(timeout)`
- `activity_snapshot()`
- `config()`
- `right()`

本轮不新增左侧功能接口。

#### 4.2 右侧 `AtIo`

右侧仍然只通过 `AtIo` 抽象。

保持：

```rust
pub trait AtIo: Send + Sync {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), CacheError>;
    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), CacheError>;
}
```

边界要求：

- `AtIo` 不知道 cache 状态。
- `AtIo` 不知道 resident/temp。
- `AtIo` 只承担右侧 I/O。
- 对右侧调用仍由 cache orchestration 安排。

#### 4.3 temp backend

temp backend 保持内部能力，不对 crate 外公开业务状态。

边界要求：

- temp backend 是 I/O 能力。
- temp catalog 是 cache 运行时状态。
- 两者不能混成一个组件。

### 5. 执行顺序

本轮建议按以下顺序推进：

1. 新建 `cache/src/cache/state/`，先拆 `actions.rs`。
2. 拆 `temp_catalog.rs`，把 temp 生命周期相关方法从 `CacheState` 收进去。
3. 拆 `waiters.rs`，收前台 dirty eviction waiter。
4. 将 `CacheState` 收成 `CacheRuntimeState`，减少裸字段写访问。
5. 新建 `cache/src/cache/orchestration/`，先迁入 planning。
6. 新建 `transitions.rs`，逐步收 remote/temp/snapshot/flush/delete completion。
7. 改造 foreground，使其只做 action 执行和 completion 回传。
8. 改造 worker，使其只做 action 执行和 completion 回传。
9. 删除或并入 `spill.rs`。
10. 删除旧的散装迁移写法。
11. 跑 `cache` 全量测试和 `test-hooks` 测试。
12. 同步正式文档和 progress。

### 6. 验收标准

代码层验收：

- `planner / foreground / worker / spill` 不再同时自由写 temp lifecycle 真状态。
- `spill.rs` 不作为长期并列业务模块保留。
- worker 不再直接提交 resident/temp 多层迁移。
- temp backend 与 temp catalog 边界清楚。
- 左侧 `Cache` 公开接口不扩散。
- 右侧 `AtIo` 接口不混入 cache 状态。

测试层验收：

- `cd cache && cargo test`
- `cd cache && cargo test --features test-hooks`
- temp v3 窗口测试仍通过。
- worker flush / retry / delete 测试仍通过。
- same-block 并发 miss 测试仍通过。
- cache perf tests 仍能跑通，指标不作为本轮优化目标，但不能出现明显行为回退。

## 开发原则约束

本轮必须严格按 `docs/development/development-principles.md` 推进。

### 1. 极简核心原则

本轮只做当前 cache 结构重构，不叠加新功能。

禁止：

- 同步实现 `pre_write`。
- 同步调整 cold write 策略。
- 提前做多套 orchestration 模式。

### 2. 激进更新原则

新的结构一旦成立，旧结构必须删除。

禁止：

- 新 orchestration 外面包旧 `planner/spill/worker`。
- 旧迁移链和新迁移链长期双轨。
- 为了降低改动量保留旧散装提交路径。

### 3. 单一真实来源原则

本轮要收住两个唯一来源：

- 运行时状态的唯一宿主：`CacheRuntimeState`
- 跨层迁移的唯一提交点：`orchestration/transitions.rs`

禁止：

- 多个模块同时直接写 temp lifecycle。
- 一个模块改 resident，另一个模块补改 temp catalog。

### 4. 边界闸口原则

本轮的核心闸口是状态迁移闸口。

要求：

- 底层只暴露本层能力。
- 中层只承载状态和 action/completion。
- 上层只通过 transitions 提交跨层迁移。

### 5. 结构重构与层次依赖原则

这是本轮主原则。

必须拆清三层：

- 底层最小能力：`touched / resident / temp`
- 中间状态、协作与适配：`cache/state`
- 上层编排管理：`cache/orchestration`

目录组织必须按稳定子组件收束：

```text
cache/src/cache/
  state/
  orchestration/
  right_io.rs
  lifecycle.rs
  mod.rs
```

不能只做文件改名，也不能只抽一个 `helper` 或 `service`。

依赖方向固定：

```text
touched/resident/temp
  <- cache/state
  <- cache/orchestration
  <- cache/mod.rs
```

禁止：

- 底层反向依赖 orchestration。
- orchestration 之外继续提交跨层迁移。
- 用中转层掩盖旧结构。

### 6. 删除优先原则

本轮重点删除：

- `spill.rs` 的长期并列业务模块地位。
- 旧的跨层直接写代码。
- 已经被 transitions 接管的桥接函数。

删除必须和测试验证同步进行，不能留下双轨。

### 7. 测试覆盖原则

本轮属于状态流转和 worker 结构重构，必须以现有窗口测试为主线回归。

重点关注：

- temp hit 读写窗口。
- ACK 前后窗口。
- dirty eviction temp slot 背压。
- worker flush / retry / delete。
- same-block read/write miss 并发。
- cache perf tests 的基线行为。

### 8. 文档跟随实现原则

草案和 todo 只是执行文档。

代码落定后必须同步：

- `docs/projects/cache/README.md`
- `docs/projects/cache/components.md`
- `docs/projects/cache/behavior-model.md`
- `docs/projects/cache/runtime-constraints.md`
- `cache/cache-SDK文档.md`
- `docs/progress/YYYY-MM-DD.md`

正式文档必须描述最终真实结构，不保留中间态。
