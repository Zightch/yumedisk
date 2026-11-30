# execution

## 定位

execution 是当前 cache 的同步重 I/O 执行层，由两处代码构成：

- `cache/src/cache/execution.rs`
- `cache/src/cache/heavy_io_gate.rs`

约定不是“所有 helper 都在一个文件里”，而是：

- 任何 right 同步 I/O 都必须经过这一层的统一执行口
- 任何这类同步 I/O 都必须经过 `HeavyIoGate`

## 组件职责

当前 execution 负责：

- 承接 `right.read_at / right.write_at`
- 在实际执行 I/O 前申请 `HeavyIoGate` 许可
- 记录 right 重 I/O 的观测点
- 给 cache 宿主提供前台 wrapper

它不负责：

- resident / `pre_write` / flush 裁决
- worker 调度
- completion 提交

## 对外接口

| 接口 | 说明 |
| --- | --- |
| `execute_right_read(...)` | 统一执行右侧读 |
| `execute_right_write(...)` | 统一执行右侧写 |
| `read_right_block(...)` | 测试/宿主用的前台读封装 |
| `write_right_block(...)` | 测试/宿主用的前台写封装 |

## HeavyIoGate

当前 `HeavyIoGate` 只有一类子预算：

- `Right`

并额外维护一层全局预算：

- `global = 4`
- `right = 4`

`HeavyIoGate` 的作用：

- 防止 right 重 I/O 无上限同时压进来
- 把真正的重 I/O 等待落在执行层，而不是散到别的组件

## 数据链

1. foreground 或 worker 决定需要执行 right I/O。
2. 调用 `execute_right_read/write`。
3. `HeavyIoGate` 先申请许可。
4. 拿到许可后，才真正调用底层 `AtIo`。
5. I/O 结果返回给调用方。
6. 调用方再通过 transitions 提交完成态。

execution 只负责“执行一次 I/O”，不解释 I/O 结果对应什么业务状态。

## 控制链

- foreground job 允许调用 execution。
- worker job 也允许调用 execution。
- execution 不决定该读 / 该写。
- execution 不登记 waiter。
- execution 不改 resident / pre_write / flush。

## 逻辑链

- right 同步 I/O 的唯一语义入口。
- `HeavyIoGate` 的唯一入口。
- 调用方和底层介质之间的最薄执行层。

`execution.rs` 里还放着一部分 resident hit copy / patch slice / hit refresh helper，
它们不改变 execution 的定位。

## 阻塞链

execution 不产生 cache 语义上的独立等待原因。

它只会产生一类局部等待：

- 调用方在 `HeavyIoGate` 前等待可用许可

这类等待只约束真正的重 I/O 并发，不替代 orchestration 的 `WaitReason`。

## 职责范围

- 不做策略
- 不做状态迁移
- 不散装写多层状态
- 只做 right I/O 执行和预算门控

相关编排和后台运行时见：

- [orchestration.md](./orchestration.md)
- [worker.md](./worker.md)
