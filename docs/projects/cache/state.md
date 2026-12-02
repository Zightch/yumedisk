# cache state

## 定位

`cache state` 位于 `cache/src/cache/state/`，是当前 cache 的状态聚合层。

它把 resident、flush 和 action 类型收在同一个锁内，供 orchestration 做一次性裁决。

## 目录组成

当前 `state/` 目录固定拆成：

- `mod.rs`
  - `CacheRuntimeState`
- `actions.rs`
  - 前台动作和等待原因类型

旧 `temp_catalog.rs`、`waiters.rs` 已随 flush 改造删除；`pre_write` 已整体删除。

## 组件职责

当前 state 只负责：

- 聚合 resident、flush
- 暴露 quiescent 判定和 activity 统计
- 定义 orchestration 需要的动作词汇

它不负责：

- touched 计算
- 前台循环
- right I/O
- 直接执行 worker job

## 对外接口

`CacheRuntimeState` 暴露给 orchestration / worker 的关键接口：

- `activity_snapshot(block_size)`
- `is_quiescent()`
- `ensure_running()`

字段本身就是协调入口：

- `resident`
- `flush`
- `force_flush_requested`
- `stop_requested`
- `mutation_epoch`（内部计数器）：远端读发起时捕获，落地前比对；本地写提交、写回
  ack/回退会推进它

动作词汇定义见 `actions.rs`：

- `ReadBlockAction`
- `WriteBlockAction`
- `PrepareInsertResult`
- `WaitReason`

## 数据链

1. resident 和 flush 都挂在 `CacheRuntimeState` 下面。
2. planning 锁内读 state，决定本次动作。
3. foreground 根据动作：
   - 直接完成
   - 等待
   - 提交 flush
   - enqueue job
4. worker 完成 I/O 后，通过 transitions 回写 state；单块远端读照常完成
   `finish_remote_load_success`，跨块 span 读和 readahead 附带块在安装前比对
   `mutation_epoch`：span 已变则放弃本次远端结果交逐块重裁；readahead 附带块已变则
   不安装。
5. quiesce / flush / stop 都以 state 聚合视角判断是否已经静止。

## 控制链

1. planning 通过 state 读取 resident / flush 谓词。
2. foreground 通过 state 提交 dirty ranges 或登记等待。
3. worker 通过 state 完成 remote load、flush install 和 flush ack。
4. transitions 通过 state 提交 resident 完成态。

## 逻辑链

state 当前只聚合“需要锁内一起判定”的组合状态：

- resident 块、dirty ranges
- flush pending/inflight、pending 字节计数、每个范围的 `due_at` / `retry_at`
- mutation epoch：远端读开始后本地是否发生过写入/写回
- 强制 flush 和停止标记

旧 temp 的 lifecycle、reader、install、slot 预算等状态不再存在。

## 阻塞链

当前等待族固定如下：

- `WaitReason::BlockLocal(...)`
  - 同块 remote load 未完成
- `WaitReason::ResidentAdmission(...)`
  - admission victim 还没 ready

flush inflight 重叠和 pending 容量超限不进入 `WaitReason`：前台提交时直接阻塞在
`state_changed` 上，inflight ack 或 scheduler 派发后继续提交。

## 职责范围

- 只做聚合与协调。
- 不承担 right I/O。
- 不直接循环等待。
- 不接 byte-to-block 映射。

相关编排与执行语义见：

- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
- [worker.md](./worker.md)
