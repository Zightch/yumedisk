# execution

## 定位

execution 是当前 cache 的同步重 I/O 执行层。

它由下面几处代码共同构成：

- `cache/src/cache/execution.rs`
- `cache/src/cache/heavy_io_gate.rs`

正式口径不是“所有 helper 都在一个文件里”，而是：

- 任何 temp/right 同步重 I/O，都必须经过这一层的统一执行口
- 任何这类同步重 I/O，都必须经过 `HeavyIoGate`

## 组件职责

当前 execution 负责：

- 承接 `right.read_at / right.write_at`
- 承接 `temp.read_block / write_block / remove_block`
- 在真正落地 I/O 前申请 `HeavyIoGate` 许可
- 记录 temp/right 重 I/O 的观测点
- 给 cache 宿主提供前台 wrapper

它不负责：

- resident / `pre_write` / temp 生命周期裁决
- worker 调度
- completion 提交

## 对外接口

当前执行层的核心入口固定为：

| 接口 | 说明 |
| --- | --- |
| `execute_right_read(...)` | 统一执行右侧整块读 |
| `execute_right_write(...)` | 统一执行右侧整块写 |
| `execute_temp_read(...)` | 统一执行 temp 读 |
| `execute_temp_write(...)` | 统一执行 temp 写 |
| `execute_temp_delete(...)` | 统一执行 temp 删除 |

当前给 cache 宿主使用的前台 wrapper，代码里实际只保留在 `execution.rs` 这一层的右侧整块入口：

- `read_right_block(...)`
- `write_right_block(...)`

它们仍然只是入口封装，真正的 temp/right I/O 最终都走 `execute_* + HeavyIoGate`。

## HeavyIoGate

当前 `HeavyIoGate` 只有两类预算类目：

- `TempLocal`
- `Right`

并额外维护一层全局预算。

当前内部默认预算固定为：

- `global = 4`
- `temp_local = 4`
- `right = 4`

当前 `HeavyIoGate` 的作用是：

- 防止 temp 和 right 重 I/O 无上限同时压进来
- 保留 temp_local / right 两条子预算
- 让真正的重 I/O 等待落在执行层，而不是继续散到别的组件

## 数据链

当前 execution 的数据链固定如下：

1. foreground 或 worker 决定需要执行 temp/right I/O
2. 调用 `execute_*`
3. `HeavyIoGate` 先申请许可
4. 拿到许可后，才真正调用底层 `TempStore` 或 `AtIo`
5. I/O 结果返回给调用方
6. 调用方再通过 transitions 提交完成态

这条链里，execution 只负责“执行一次 I/O”，不负责“解释 I/O 结果对应什么业务状态”。

## 控制链

当前 execution 的控制链固定如下：

- foreground job 允许调用 execution
- worker job 也允许调用 execution
- execution 不自己决定是否该读 / 该写 / 该删
- execution 不自己登记 waiter
- execution 不自己改 resident / `pre_write` / temp catalog

也就是说，它只接执行指令，不接业务裁决职责。

## 逻辑链

当前 execution 的逻辑角色固定如下：

- temp/right 同步重 I/O 的唯一语义边界
- `HeavyIoGate` 的唯一落地点
- 调用方和底层介质之间的最薄执行层

当前代码里，`execution.rs` 还放着一部分 resident hit copy / patch slice / hit refresh helper。

这些 helper 不改变 execution 的正式定位：

- temp/right 重 I/O 仍然必须从这里过
- completion 仍然不在这里提交

## 阻塞链

execution 不产生 cache 语义上的独立等待原因。

它当前只会产生一类局部等待：

- 调用方在 `HeavyIoGate` 前等待可用许可

这类等待的性质是：

- 只约束真正的重 I/O 并发
- 不改变 resident / `pre_write` / temp 的业务语义
- 不替代 orchestration 的 `WaitReason`

## 边界

execution 的正式边界必须继续收紧：

- 不做策略
- 不做状态迁移
- 不散装写多层状态
- 只做 temp/right I/O 执行和预算门控

相关编排和后台运行时见：

- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
