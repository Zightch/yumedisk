# Cache 运行状态

`cache/src/cache/state/mod.rs` 的 `CacheRuntimeState` 由运行时的一把主锁保护。`Cache` 只持有共享运行时和线程句柄，worker 不反向持有 `Cache`。
主锁不跨越后端 I/O、队列等待、回复等待或线程回收。

| 持有者 | 事实与决策 |
| --- | --- |
| `TwoQueueResident` | FIFO/LRU、加载占位、块内容、最新脏区间、晋升和淘汰条件 |
| `FlushState` | 已提交的 pending/inflight、容量压力、合并、派发和失败退避 |
| `Readahead` | 上一次预取的结束位置与连续级别，按块、四倍块、配置窗口推进 |
| `CacheRuntimeState` | 停止、强制写回、resident 与 flush 的交接、组合状态查询 |

## 一致性

- `submit_dirty` 持锁借用 resident 的最新脏区间，交给 `try_submit` 整批判定。仅在接收成功后清脏。等待后必须重新选择候选并读取最新数据。
- 后端读开始时捕获 `FlushState::mutation_epoch()`。提交、确认、失败退回都在 Flush 内推进纪元。
- 主块由 `LoadingRemote` 占位保护，成功安装，失败撤销。跨度读和预取附带块没有占位：
  跨度读登记观察者，Flush 在观察期间按范围记录变更；读完只对与变更范围重叠的缺失块
  逐块重判，其余块仍可 overlay 或安装。没有活动跨度读时不保留变更日志。预取仍按全局
  纪元判断，纪元改变时不安装附带块。

## 查询与等待

- `has_dirty_data` 只检查是否存在脏数据；诊断的 `dirty_block_count` 才按块号去重计数。
- `is_quiescent` 要求未停止、resident 全部 Ready 且干净、pending 和 inflight 均空，不代表所有前台请求退出。
- `resident_changed` 通知加载完成或撤销；`state_changed` 通知排空、容量和重叠等待者；`producer_changed` 通知 scheduler。各等待者醒来后重新检查自己的谓词。
- 任务队列另有独立的等待谓词和停止状态，详见 [worker](./worker.md)。

相关：[前台编排](./orchestration.md)、[执行入口](./execution.md)、[运行约束](./runtime-constraints.md)。
