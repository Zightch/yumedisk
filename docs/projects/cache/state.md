# cache state

## 定位

`cache state` 位于 `cache/src/cache/state/`，是当前 cache 的状态聚合层。

它不是独立的缓存策略层，而是 resident、`pre_write`、temp catalog、waiters 和 action 类型的统一持有者与协调入口。

## 目录组成

当前 `state/` 目录固定拆成：

- `mod.rs`
  - `CacheRuntimeState`
- `actions.rs`
  - 前台/后台动作和等待原因类型
- `temp_catalog.rs`
  - temp lifecycle / reader / install / active op
- `waiters.rs`
  - 前台等待计数

## 组件职责

当前 state 只负责：

- 聚合 resident、`pre_write`、temp catalog、waiters
- 暴露跨层协调谓词
- 暴露 temp reservation / reader / install 的统一入口
- 暴露等待计数和 quiescent 判定
- 定义 orchestration 需要的动作词汇

它不负责：

- touched 计算
- 前台循环
- temp/right I/O
- 直接执行 worker job

## 对外接口

当前 `CacheRuntimeState` 暴露给 orchestration / worker 的关键接口可以按四类理解。

resident / `pre_write` / temp 聚合：

- `activity_snapshot()`
- `temp_live_count()`
- `is_quiescent()`

temp 协调谓词：

- `has_active_temp_op()`
- `has_snapshot_temp_write()`
- `resident_admission_blocked_by_temp_op()`
- `resident_promotion_blocked_by_temp_state()`
- `has_resident_temp()`
- `has_alive_spilled_dirty()`
- `is_temp_installing()`
- `can_reserve_new_temp_slot()`

temp reservation / completion：

- `reserve_snapshot_temp_write()`
- `reserve_temp_flush()`
- `reserve_temp_delete()`
- `finish_temp_op()`
- `select_alive_temp_for_flush()`
- `select_retired_temp_for_delete()`
- `install_resident_temp()`
- `spill_resident_temp()`
- `finish_dirty_victim_snapshot()`
- `install_pre_write_temp()`
- `retire_temp_after_flush_success()`
- `remove_retired_temp()`

reader / install / waiter：

- `try_begin_spilled_dirty_reader()`
- `try_begin_spilled_dirty_install()`
- `finish_spilled_dirty_reader()`
- `finish_temp_install()`
- `move_spilled_dirty_to_resident_temp()`
- `begin_foreground_dirty_eviction_waiter()`
- `release_foreground_dirty_eviction_waiter()`
- `has_foreground_dirty_eviction_waiters()`

动作词汇定义见 `actions.rs`：

- `ReadBlockAction`
- `WriteBlockAction`
- `WaitReason`
- `TempWriteReservation`
- `QueuedTempWrite`
- `QueuedPreWriteDrain`
- `WorkerAction`

## 数据链

当前 state 的数据链固定如下：

1. resident、`pre_write`、temp catalog 都挂在 `CacheRuntimeState` 下面
2. planning 锁内读 state，决定本次动作
3. foreground 根据动作词汇决定：
   - 直接完成
   - 等待
   - enqueue job
4. worker 完成 I/O 后，再通过 transitions 回写 state
5. quiesce / flush / stop 都以 state 聚合视角判断全局是否已经静止

因此 state 当前是“统一持有 + 统一协调”，不是“统一执行”。

## 控制链

当前 state 的控制链固定如下：

1. planning 通过 state 读取 resident / `pre_write` / temp 谓词
2. foreground 通过 state 登记和释放 waiter
3. worker 通过 state 预留 snapshot / flush / delete / reader / install
4. transitions 通过 state 提交 temp 完成态、resident 完成态和 `pre_write` handoff 完成态

这条控制链的重点是：

- resident 不直接改 temp
- `pre_write` 不直接改 resident / temp
- temp backend 不直接改 cache 业务状态
- 跨层完成态统一先回到 state / transitions

## 逻辑链

state 当前的逻辑角色固定如下：

- 它是 cache 当前所有“需要锁内一起判定”的组合状态
- 它负责提供最小必要的协调谓词
- 它负责把 orchestration 的动作词汇确定下来

当前 waiters 也刻意收得很窄：

- 只有 `foreground_dirty_eviction_waiters`

也就是说，state 不追求成为第二套复杂业务层，只负责把跨层 coordination 收紧到一个地方。

## 阻塞链

state 自己不主动等待，但它承载了前台等待判定所需的统一信息。

当前等待族固定如下：

- `WaitReason::BlockLocal(...)`
- `WaitReason::ResidentAdmission(...)`
- `WaitReason::TempBudget(...)`

当前前台真正会登记计数的 waiter 只有：

- `DirtyEvictionSlotsFull`

也就是：

- temp slot 背压需要显式登记 / 释放 waiter
- 其他块级或 resident admission 等待，只依赖 condvar 重判，不单独维护等待计数

## 职责范围

state 的职责范围必须继续收紧：

- 只做聚合与协调
- 不承担 temp/right I/O
- 不直接循环等待
- 不接 byte-to-block 映射

和 state 配套的编排与执行语义见：

- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
- [worker.md](./worker.md)
