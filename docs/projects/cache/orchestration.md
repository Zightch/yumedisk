# orchestration

## 定位

`orchestration` 位于 `cache/src/cache/orchestration/`，是当前 cache 的编排层。

它把前台读写请求收成固定四步：

1. 裁决
2. 排队
3. 等待
4. 重判

真正的同步重 I/O 不在 orchestration 内直接执行。

## 目录组成

当前 `orchestration/` 目录固定拆成：

- `planning.rs`
  - 锁内动作选择和必要 reservation
- `foreground.rs`
  - 前台循环、等待、reply 接收和重判
- `transitions.rs`
  - completion 的统一提交口
- `jobs.rs`
  - exec / send 队列和 job reply 通道
- `worker/`
  - 后台运行时，按角色拆成 `spawn.rs`、`scheduler.rs`、`executor.rs`、`send.rs`、`jobs.rs`

其中 `worker/` 的后台运行时细节，归到 [worker.md](./worker.md)。

## 组件职责

当前 orchestration 负责：

- 逐个 touched block 做 resident / `pre_write` / temp / remote 裁决
- 把裁决结果表达成固定动作词汇
- 把需要重 I/O 的动作排进 exec/send 队列
- 按等待原因挂起并重判
- 在 worker 完成后统一提交跨层完成态

它不负责：

- touched 计算
- resident / `pre_write` / temp 的底层数据结构
- 真正的 temp/right I/O 执行

## 动作词汇

当前读动作词汇固定为：

- `Copied`
- `LoadRemote`
- `LoadTemp`
- `MaterializePreWrite`
- `WriteDirtyVictimSnapshot`
- `Wait`

当前写动作词汇固定为：

- `Patched`
- `LoadRemote`
- `LoadTempForInstall`
- `PreWritePatched`
- `PromotePreWriteToTemp`
- `DrainOldestPreWriteAndRetry`
- `WriteDirtyVictimSnapshot`
- `Wait`

当前等待原因固定为三类：

- `BlockLocal`
- `ResidentAdmission`
- `TempBudget`

## 数据链

当前 orchestration 的数据链固定如下：

1. `read_locked()` / `write_locked()` 先拿到 `TouchedBlock`
2. planning 在锁内查看 resident、`pre_write`、temp 和 state 谓词
3. 若是命中快路径：
   - 直接 copy / patch / `pre_write` merge
4. 若需要重 I/O：
   - 只产生 action
   - foreground 再把 action 变成 job
5. worker 执行 job 后，把 completion 回交 transitions
6. transitions 再把 resident、`pre_write`、temp catalog、waiter 的完成态一起提交
7. 前台醒来后重新锁内判定，不信任旧动作结果直接复用

这条链的重点是：

- action 是决策结果
- job 是执行载体
- transition 是完成提交口

## 控制链

当前 orchestration 的控制链固定如下：

1. 前台先锁住 state
2. planning 只做当前块的一次性裁决
3. 命中快路径则立即返回
4. 遇到等待原因则挂到对应 condvar
5. 遇到重 I/O 动作则 enqueue job，并等待 reply
6. reply 返回后，不直接信任旧状态，而是重新回到锁内重判

等待口当前固定映射为：

- `BlockLocal`
  - `block_local_changed`
- `ResidentAdmission`
  - `resident_admission_changed`
- `TempBudget`
  - `temp_budget_changed`

`DirtyEvictionSlotsFull` 还有一个额外控制细节：

- 前台第一次进入这个等待时，会登记 `foreground_dirty_eviction_waiter`
- 退出等待或请求结束时，再释放该 waiter

## 逻辑链

当前 orchestration 的逻辑角色固定如下：

- 前台只裁决、排队、等待、重判
- 跨 resident / `pre_write` / temp 的 handoff，不允许散落在各层自己提交
- transitions 是当前唯一 completion 提交口

因此这版结构拒绝下面这些写法：

- resident 直接改 temp 状态
- `pre_write` 直接改 resident 状态
- temp backend I/O 成功后直接越层散装改多层状态
- 前台自己直接执行 temp/right I/O

## 阻塞链

当前前台阻塞约定固定如下。

块级阻塞：

- `SnapshotWriteInProgress`
- `RemoteLoadInProgress`
- `TempInstallInProgress`
- `PreWriteReservationInProgress`

resident admission 阻塞：

- `VictimTempOpInProgress`
- `VictimNotReady`
- `VictimHasPendingPatches`

temp 预算阻塞：

- `DirtyEvictionSlotsFull`

当前前台阻塞的固定规则是：

- resident hit 不因为无关 miss 被全局拖住
- `pre_write` 命中已有元素的 merge 写，不因为 `pre_write_slots` 满而阻塞
- 满整块 `pre_write` 拿不到 temp 预算时，不自动变成新的全局阻塞
- 真正需要新 temp 预算才能继续的 miss，才走 `DirtyEvictionSlotsFull`

## 职责范围

orchestration 的职责范围必须继续收紧：

- 不直接做 touched 计算
- 不直接执行 temp/right I/O
- 不接管底层块表
- 不在 completion 路径散装改多层状态

执行与后台运行时细节分别见：

- [execution.md](./execution.md)
- [worker.md](./worker.md)
