# worker runtime

## 定位

worker runtime 位于：

- `cache/src/cache/orchestration/jobs.rs`
- `cache/src/cache/orchestration/worker/`

`worker/` 目录按角色拆分：

- `mod.rs`：声明子模块
- `spawn.rs`：创建 scheduler、executor 和 send 线程
- `scheduler.rs`：选择 delete、send、producer 动作并派发
- `executor.rs`：执行非 send job
- `send.rs`：执行 `Alive temp -> right.write_at`
- `jobs.rs`：worker job 词汇、reply 通道和 condvar 唤醒

它是当前 cache 的后台执行层，负责把 foreground 或 scheduler 产出的 job 真正跑完。

## 角色分工

当前后台运行时固定拆成三类角色：

- `scheduler worker`
  - 只做调度和 job 派发
  - 不自己执行 temp/right I/O
- `executor workers`
  - 只执行非 send job
- `send workers`
  - 只执行 `Alive temp -> right.write_at`

当前线程数规定如下：

- scheduler worker
  - 固定 1 个
- executor workers
  - 固定 `DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM`
  - 当前代码值为 `4`
- send workers
  - 数量直接取 `temp_io_parallelism`

## JobRuntime

当前 `JobRuntime` 固定拆成两条队列：

- `exec_queue`
- `send_queue`

其中：

- exec queue 承接 snapshot、drain、materialize、remote load、temp install、temp read、delete
- send queue 只承接 `FlushTempToRight`

这条拆分的约定是：

- `temp_io_parallelism` 只约束 send 路径
- snapshot / drain / delete / materialize 不再和 send 抢同一条逻辑队列

## Job 类型

当前 exec queue 的 job 固定包括：

- `SnapshotTempWrite`
- `DeleteTemp`
- `DrainPreWriteToTemp`
- `LoadRemoteForForegroundRead`
- `LoadRemoteToResident`
- `LoadTempToResident`
- `ReadTempForForeground`
- `MaterializePreWriteForForegroundRead`

当前 send queue 的 job 固定只有：

- `FlushTempToRight`

## 数据链

当前 worker 的数据链固定如下：

1. foreground 产生 job 并 enqueue
2. 或 scheduler 选择 producer / send / delete 动作并 enqueue
3. executor / send worker 取 job
4. 通过 execution 层执行真正的 temp/right I/O
5. 执行完成后，通过 transitions 把结果提交回 state
6. 再唤醒前台 condvar 和其他 worker 继续推进

也就是说，worker 负责“把动作执行完”，但完成态仍然必须统一回交。

## 控制链

当前 scheduler 的动作选择顺序固定为：

1. 先 delete 已退休且可删除的 temp
2. 再 send 已存在的 `Alive temp`
3. 在 scan tick 或强制 flush 时，再 drain `pre_write`
4. 在 scan tick 或强制 flush 时，最后才为 resident dirty 新建 snapshot temp

当前还有三条固定细节：

- send 只选择 `Alive` 的 `spilled_dirty` 或 `resident_temp`
- `pre_write` 到龄 drain 会优先挑已满整块元素，再挑超过 TTL 的 partial 元素
- 若已有前台 `DirtyEvictionSlotsFull` waiter，scheduler 不再新增 resident dirty snapshot，但仍继续 send 和 delete

当前 scan 路径也不是“只做一个动作就睡回去”，而是：

- 只要当前 scan 窗口有效
- 且还能继续选出 producer 动作
- 就持续派发，直到本轮无可做项

## 逻辑链

当前 worker runtime 的逻辑角色固定如下：

- foreground 不再自己做 temp/right 重 I/O
- send、producer、delete 三条后台责任已经拆开
- `temp_io_parallelism` 已经收成 send-only 语义

当前结构的目标，就是避免把：

- resident snapshot
- `pre_write` drain
- temp send
- temp delete

重新混回一条阻塞链里。

## 阻塞链

worker 当前约定是“能做就做，不能做就跳过”，而不是原地死等。

具体固定为：

- scheduler 选不到合法动作
  - 直接等待下一次触发
- `pre_write` drain 拿不到 temp slot
  - 本轮不派发
- resident dirty snapshot 拿不到 temp slot
  - 本轮不派发
- `temp_flush_in_flight_count >= temp_io_parallelism`
  - 本轮不再新增 send
- delete 不满足 reader / active op 条件
  - 本轮不派发

也就是说，worker 自己不应成为新的长期阻塞点。

## 职责范围

worker runtime 的职责范围必须继续收紧：

- scheduler 只做选择和派发
- executor / send worker 只做执行
- completion 统一回到 transitions
- worker 不直接越层散装改 resident / `pre_write` / temp catalog 状态

相关裁决和执行范围见：

- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
