# worker runtime

## 定位

worker runtime 位于：

- `cache/src/cache/orchestration/jobs.rs`
- `cache/src/cache/orchestration/worker/`

`worker/` 目录按角色拆分：

- `spawn.rs`：创建 scheduler、executor 和 send 线程
- `scheduler.rs`：选择 send 批次、处理 producer scan
- `executor.rs`：执行 remote load / flush install / pre-write 物化
- `send.rs`：执行 flush range -> `right.write_at`
- `jobs.rs`：worker job 词汇、reply 通道和 condvar 唤醒

## 角色分工

当前后台运行时固定拆成三类角色：

- `scheduler worker`（1 个）
  - 只做调度和 job 派发
  - producer scan 只做内存提交，不执行 I/O
- `executor workers`（`DEFAULT_GLOBAL_HEAVY_IO_PARALLELISM`，当前 4 个）
  - 执行 remote load、flush install、pre-write 物化
- `send workers`（`flush_io_parallelism` 个）
  - 只执行 flush range -> `right.write_at`

## JobRuntime

`JobRuntime` 固定拆成两条队列：

- `exec_queue`
- `send_queue`

其中：

- exec queue 承接 remote load、flush install、pre-write 物化
- send queue 只承接 `FlushRange`

`flush_io_parallelism` 只约束 send 路径。

## Job 类型

exec queue：

- `LoadRemoteForForegroundRead`
- `LoadRemoteToResident`
- `LoadFlushForForegroundRead`
- `LoadFlushToResident`
- `MaterializePreWriteForForegroundRead`

send queue：

- `FlushRange`

## 调度顺序

scheduler 每轮固定按下面顺序选择：

1. 若 flush pending 非空且 inflight 为空：把整批 pending 移入 inflight，派发 send job。
2. 若 scan 到期或收到强制 flush：
   - 提交到龄 `pre_write` 条目
   - 提交 resident dirty ranges
3. 没有可派发动作时等待 `producer_changed`。

producer scan 是纯内存提交，不执行 I/O；与 inflight 重叠的范围本轮跳过，
下一轮再试。scan 没有产生新范围时立即回到等待，避免忙等。

## 数据链

1. foreground 产生 job 并 enqueue。
2. scheduler 产生 send job 或直接提交 flush pending。
3. executor / send worker 取 job。
4. 通过 execution 层执行 right I/O。
5. 完成后通过 transitions 把结果提交回 state。
6. 唤醒前台 condvar 和 scheduler 继续推进。

## 控制链

- `pre_write` 到龄提交优先于 resident dirty 提交。
- 强制 flush 时 TTL 门槛压到 `0`。
- resident dirty 提交按 block index 顺序进行；遇到 inflight 重叠立即停止本轮。
- flush 失败的范围退回 pending，下一轮重试。

## 阻塞链

worker 约定“能做就做，不能做就跳过”：

- 没有 pending 或 inflight 未空：不新增 send
- 范围与 inflight 重叠：本轮跳过
- 没有 producer 动作：等待下一次触发

worker 自己不应成为新的长期阻塞点。

## 职责范围

- scheduler 只做选择和派发
- executor / send worker 只做执行
- completion 统一回到 transitions
- worker 不直接越层散装改 resident / pre_write / flush

相关裁决和执行范围见：

- [orchestration.md](./orchestration.md)
- [execution.md](./execution.md)
