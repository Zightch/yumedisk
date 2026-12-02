# worker runtime

## 定位

worker runtime 位于：

- `cache/src/cache/orchestration/jobs.rs`
- `cache/src/cache/orchestration/worker/`

`worker/` 目录按角色拆分：

- `spawn.rs`：创建 scheduler、executor 和 send 线程
- `scheduler.rs`：选择 send 批次、处理 producer scan
- `executor.rs`：执行 remote load / flush 拼块
- `send.rs`：执行 flush range -> `right.write_at`
- `jobs.rs`：worker job 词汇、reply 通道和 condvar 唤醒

## 角色分工

当前后台运行时固定拆成三类角色：

- `scheduler worker`（1 个）
  - 只做调度和 job 派发
  - producer scan 只做内存提交，不执行 I/O
  - 扫描先检查 `flush_pending_limit_bytes`；容量不足时停止本轮，并留下一次性的
    `producer_capacity_pressure`，让 scheduler 至少派发一个最老范围
- `executor workers`（`DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM`，当前 4 个）
  - 执行 remote load、flush 拼块
- `send workers`（`flush_io_parallelism` 个）
  - 只执行 flush range -> `right.write_at`

## JobRuntime

`JobRuntime` 固定拆成两条队列：

- `exec_queue`
- `send_queue`

其中：

- exec queue 承接 remote load 和 flush 拼块
- send queue 只承接 `FlushRange`

`flush_io_parallelism` 只约束 send 路径。

## Job 类型

exec queue：

- `LoadRemoteForForegroundRead`
- `LoadFlushForForegroundRead`

send queue：

- `FlushRange`

## 调度顺序

scheduler 每轮固定按下面顺序选择：

1. 若 flush pending 非空且 inflight 为空：`take_batch` 选出到期/最老范围移入
   inflight，派发 send job。
2. 若 scan 到期或收到强制 flush：把 resident dirty ranges 提交进 flush pending。
   扫描逐块检查 pending 容量；容量不足时停止本轮，并置一次性的
   `producer_capacity_pressure`。提交成功产生新范围时立即回到循环顶部再派发。
3. 扫描停下后如果还有 `producer_capacity_pressure` 且 inflight 为空，再尝试
   `take_batch`，至少派发一个最老范围；如果全部范围都在失败退避中而选不出来，
   `take_batch` 会清掉压力，下面按 `next_due_in` 正常等待。
4. 没有可派发动作时等待 `producer_changed`。

`take_batch` 的选取顺序：

- 强制 flush 时忽略 TTL，但处于失败退避中的范围仍要等到 `retry_at`；
- 否则先选 `ready_at() <= now`（TTL 与退避都到期）的范围；
- pending 字节超过 `flush_pending_limit_bytes` 时，额外从最老范围开始选，
  直到释放够容量；
- 有前台容量等待者或后台扫描压力时，即使 pending 刚好等于上限，也至少派发一个
  最老范围；
- 单批受 `flush_batch_max_bytes` 软约束，单个超大范围不拆分。

等待时间取 `min(dirty_scan_interval, next_due_in)`；有 inflight 时直接按
`dirty_scan_interval` 等待，因为 ack 会主动唤醒 scheduler。`next_due_in` 已包含
失败范围的 `retry_at`，所以失败不会让 scheduler 原地空转。

producer scan 是纯内存提交，不执行 I/O；与 inflight 重叠的范围本轮跳过，
下一轮再试。scan 没有产生新范围时立即回到等待，避免忙等。

## 数据链

1. foreground 产生 job 并 enqueue。
2. scheduler 产生 send job。
3. executor / send worker 取 job。
4. 通过 execution 层执行 right I/O。
5. 完成后通过 transitions 把结果提交回 state。
6. 唤醒前台 condvar 和 scheduler 继续推进。

## 控制链

- 强制 flush 时忽略 TTL，但失败退避中的范围仍要等到 `retry_at`。
- resident dirty 提交按 block index 顺序进行；遇到 inflight 重叠或 pending 容量不足
  立即停止本轮。
- flush 失败的范围退回 pending，保留数据和 `first_seen`，按失败次数做
  10ms、20ms、40ms……上限 1s 的指数退避；scheduler 按 `retry_at` 等待，
  不是下一轮立即重试。
- 失败范围与等待期间的新提交合并时，`failures` 取最大、`retry_at` 取最晚，
  避免刚失败的范围被新数据提前放行。

## 阻塞链

worker 约定“能做就做，不能做就跳过”：

- flush 没有可派发范围，或上个批次 inflight 未空：不新增 send
- 范围与 inflight 重叠：本轮跳过
- 没有 producer 动作：等待下一次触发

worker 自己不应成为新的长期阻塞点。

## 职责范围

- scheduler 只做选择和派发
- executor / send worker 只做执行
- completion 统一回到 transitions
- worker 不直接越层散装改 resident / flush

相关裁决和执行范围见：

- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
