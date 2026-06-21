# 阻塞模型

## 定位

本文只描述当前 `cache` 的阻塞链、放行边界和 worker 的跳过口径。

本文不重复定义前台读写命中、miss、淘汰和 flush 的整体行为；这些内容统一放在 [行为模型](./behavior-model.md)。

本文也不展开 temp 生命周期、reader token、slot 计数和锁/I/O 边界；这些内容统一放在 [运行约束](./runtime-constraints.md)。

## 总原则

当前正式口径先收紧为 6 条：

- 阻塞只用于两类情况：
  - 同块权威交接尚未完成
  - miss 继续推进所需的新资源当前不可得
- `read hit`
  - 不因为无关 miss 或后台 flush 被全局拖住
- `write hit`
  - 不因为无关 miss 或后台 flush 被全局拖住
- 命中已有 `pre_write` 元素的合并写
  - 不因为 `pre_write` 容量已满而被连带阻塞
- `FIFO -> LRU` 提升是 best-effort
  - 提升失败只代表队列退让
  - 不构成前台阻塞
- `spilled_dirty(Alive)` 在 worker flush 期间仍允许承担前台 miss 数据源
- 满整块 `pre_write` 在 temp 预算不足时仍可继续持有权威，不要求前台立刻阻塞
- worker 只做“能做就做，不能做就跳过”的周期推进
  - 不为容量条件或块状态原地等待

## 阻塞源分类

当前代码里的前台等待原因，逻辑上应理解为 3 类。

### 块级阻塞

这类阻塞只影响同一个 `block_index`。

- `SnapshotWriteInProgress`
  - 同块 resident-temp snapshot 正在形成权威 temp
- `RemoteLoadInProgress`
  - 同块 aligned remote read 仍在进行
- `TempInstallInProgress`
  - 同块 `spilled_dirty(Alive)` 正在被安装回 resident
- `PreWriteReservationInProgress`
  - 同块 `pre_write` 正在被读物化或 drain 到 temp

这类阻塞的共同特点是：

- 不会传播到别的块
- 只要当前块的 handoff 完成，请求即可继续重判

### resident 装入阻塞

这类阻塞只影响“需要新建 resident 块”的 miss。

当前 resident admission 的直接 blocker 固定有 3 类：

- `VictimTempOpInProgress`
  - FIFO 头 victim 仍有 temp 侧活动操作
- `VictimNotReady`
  - FIFO 头 victim 仍处于 loading
- `VictimHasPendingPatches`
  - FIFO 头 victim 还有待应用 patch

这类阻塞的特点是：

- 不影响已经 resident hit 的块
- 不影响单纯的队列 hit 刷新
- 只影响需要腾 resident 位置的 miss

### temp 预算阻塞

这类阻塞只影响“需要新 temp 预算才能继续”的路径。

当前固定有两种预算来源：

- `DirtyEvictionSlotsFull`
  - `Alive temp` 数已达到 `temp_slots`
- `TempIoSlotsFull`
  - slot 计数内的 temp I/O 并发已达到 `temp_io_parallelism`

其中要特别区分：

- `DirtyEvictionSlotsFull`
  - 是正式前台背压
  - 会登记 foreground waiter
- `TempIoSlotsFull`
  - 只是瞬时并发预算已满
  - 前台会等待状态变化后重判
  - 但不登记 foreground dirty-eviction waiter

当前会落入这组预算阻塞的典型路径有两类：

- dirty victim 需要新 temp snapshot 才能离开 resident
- `pre_write` 已满，当前写需要新建元素，且最老元素回收也拿不到 temp 预算

## 影响矩阵

### 前台读

- resident hit
  - 直接放行
- resident miss + `spilled_dirty(Alive)` hit
  - 直接从 temp 读
  - 不安装 resident
- resident miss + temp miss + `pre_write` hit
  - 需要先物化整块并安装 resident
  - 若同块 `pre_write` reservation 已在进行，则等待
- 同块 `SnapshotWriteInProgress`
  - 等待
- 同块 `PreWriteReservationInProgress`
  - 等待
- 同块 `RemoteLoadInProgress`
  - 等待
- miss 需要新 resident，且 FIFO 头 victim 当前不可处理
  - 等待

### 前台写

- resident hit
  - 直接 patch
- resident miss + `spilled_dirty(Alive)` hit
  - 从 temp 取完整块
  - 安装 resident
  - 再 patch
- resident miss + authoritative temp miss
  - 先进入 `pre_write`
  - 命中已有 `pre_write` 元素时直接合并，不因 `pre_write` 满而阻塞
- 同块 `SnapshotWriteInProgress`
  - 等待
- 同块 `RemoteLoadInProgress`
  - 等待
- 同块 `TempInstallInProgress`
  - 等待
- 同块 `PreWriteReservationInProgress`
  - 等待
- miss 需要新 resident，且 FIFO 头 victim 当前不可处理
  - 等待
- dirty victim 需要新 temp snapshot，且 temp 预算不足
  - 等待
- `pre_write` 已满且需要新建元素，但最老元素回收拿不到 temp 预算
  - 等待

## 明确不构成阻塞的点

下面这些点虽然会影响内部推进顺序，但不应被视为前台阻塞源：

- `FIFO -> LRU` 提升失败
  - 当前 hit 已经完成
  - 只是本次不提升
- worker flush 正在写右侧
  - 只要 `spilled_dirty` 仍是 `Alive`
  - 前台 `read miss` 仍可直接从 temp 取数
  - 前台 `write miss` 仍可从 temp 取完整块后安装 resident
- `pre_write` 已满整块但暂时没拿到 temp 预算
  - 同块后续写仍可继续合并
  - 不是新的全局阻塞理由
- `DeadPendingDelete`
  - 已经不再占用 `Alive temp` 预算
  - delete 只是物理收尾
  - 不是新的前台阻塞理由

## worker 口径

当前 worker 的正式口径应理解为：

- worker 是周期推进器，不是前台请求方
- worker 只在周期 tick 或强制 flush 请求后选一轮可执行动作
- 选不到动作时直接结束本轮，不等待新条件

动作优先级固定为：

1. flush 已存在的 `Alive temp`
2. delete 已退休且可删的 temp
3. drain 到龄 `pre_write`
4. 为 resident dirty 新建 snapshot temp

如果已经存在前台 `DirtyEvictionSlotsFull` waiter：

- worker 不再新增 resident dirty snapshot
- 但仍继续 flush 已有 temp
- 也仍继续 delete retired temp

这样做的目的，是优先把 temp 资源让回给前台 miss，而不是继续扩张后台压力。

## 与观测指标的关系

当前性能统计里的：

- `wait_generic_*`
- `wait_temp_slot_*`

仍然是聚合指标，不是一一对应的完整阻塞矩阵。

当前正式口径应理解为：

- `wait_temp_slot_*`
  - 主要反映 `DirtyEvictionSlotsFull`
- `wait_generic_*`
  - 聚合记录块级阻塞、resident admission 阻塞和 `TempIoSlotsFull`

更细的性能评测口径见 [性能指标](./perf.md)。
