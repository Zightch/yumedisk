# KMDF 会话关闭与客户端终止（收尾）

状态：主体已实现，剩余关闭消息有界化与复位验证。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. **关闭消息有界**：`RemoveAllDisks(close)` 的同步 IOCTL 不能无限等待；预算到期后
   放弃等待并继续关闭。
2. **复位后干净**：正常退出或强杀后，控制设备能立即接受新会话，不留下 target 或
   devnode；新进程能直接建盘。
3. **正常退出不变慢**：带盘的正常退出同样在毫秒级完成关闭，不因本轮改动多等。
4. **强杀可回收**：进程在关闭预算内被系统回收，不需要重启设备或 VM。
5. **看门狗同路线**：心跳超时调用同一个关闭函数，不在定时器回调里无限等待。
6. **不改协议、不改 STOP 握手**：只动会话关闭路径。

## 2. 当前现状

已实现并在分支 `fix/session-close` 上：

- miniport 关闭契约：`ControlEndpointClosing` 拒绝新提交；
  `RemoveAllDisks(close)` 先置关闭、清端点，再完成所有 owner，最后复位 session。
- KMDF 统一关闭：`ControlSessionClose` 用 `State` CAS 选举一个 owner，正常退出、
  看门狗、强杀共用；5 s 共享预算；活动 slot 表；超时后强制完成并 abandon。
- 直接端点回调在 `Closing` 时接管完成，避免提交者线程已死、`CompletionState`
  停在 0/2 永远不释放。
- 看门狗改为调用统一关闭；文件清理不再在 drain 前 `WdfTimerStop(TRUE)`。

实测结果：

- 无盘强杀：0.6 s 消失，互斥量释放。
- 带盘强杀：正式构建约 9.4 s，与“跳过关闭消息”的 9.97 s 基线一致；30 s 预算
  且跳过关闭消息的强制路径在 41 s 回收进程，验证了 abandon 分支。
- 带盘正常退出后出现过控制设备 busy（win32=170）和磁盘残留：根因是
  `ControlSendSessionCleanup` 曾是无界同步 IOCTL；现已改为有界 IRP，并在超时后
  不解引用 miniport 文件对象。
- 人工丢弃关闭消息的测试（SCSI 侧不回 `RemoveAllDisks(close)`）中，进程在 30 s
  后仍然卡在终止态。说明除了 slot 之外还有别的挂起请求让 KMDF 文件对象无法删除；
  最可能是 `WriteAckBatch` 这类只走 `InFlightRequestCount`、没有进入活动表的同步
  请求。
- 最终构建上的正常退出带盘（stdin EOF）同样失败：`WaitForExit(20000)` 返回 False，
  但 `Get-Disk` 已无 YumeDisk、关闭消息的 target 移除生效。卡点在关闭后半段，
  不在关闭消息本身。
- `rm target=0` 独立复现：BackendRust 只打印 `[remove] before AkRemoveDisk`；
  KMDF 在 `ControlProxyMessage` 前后的 stage 30/31 都存在。说明 miniport 的
  RemoveDisk 已完成、KMDF 转发已返回，卡点在 `AkDiskRemove` 之后的
  `AkDiskStopWorkers`：某个 AppKernel worker 仍阻塞在内核调用上。

## 3. 工作内容（按顺序）

1. **排查非 slot 的在途请求**：人工丢弃关闭消息时，确认是哪一类 `InFlightRequestCount`
   没有归零。把 `WriteAckBatch` 等同步命令也纳入可强制完成的跟踪，或在关闭时
   主动完成它们的 WDF 请求。
2. **有界关闭消息的实测**：在响应正常的 miniport 上验证正常退出/强杀带盘，确认
   设备立即 open、无残留盘。
3. **复位验证**：人工无响应场景下，进程在预算内回收；设备处于 abandoned，
   记录 reconfigure 或重启能否恢复。
4. **看门狗实测**：挂起应用超过 10 s，会话被关闭，新会话可打开。
5. **文档与归档**：更新 `io-lifecycle.md` 会话销毁一节；progress 记录本轮实测。

## 4. 实现细节

- 有界关闭消息已实现：`ControlSendSessionCleanupBounded` 自行构建 IRP，完成例程
  取状态、释放 IRP，引用计数保证超时后上下文由完成路径释放；超时返回
  `STATUS_TIMEOUT`。
- 超时后的 `ControlAbandonMiniportHandle` 只丢引用，不 `ZwClose`、不
  `ObDereferenceObject`，避免文件对象删除等待挂起的关闭 IRP。
- 下一步排查同步请求：
  - `WriteAckBatch` 等命令走 `ControlSessionAcquire`，只有 InFlight 计数，没有
    活动表记录；
  - 给同步命令增加与 slot 相同的“持有中的 WDFREQUEST”登记，或让关闭路径主动
    `WdfRequestComplete(STATUS_CANCELLED)`；
  - 完成时同步扣减 InFlight，并避免与原来的同步完成路径重复完成。
- 诊断：如果仍无法定位，临时把关闭各阶段的计数写到事件日志或固定文件，确认
  InFlight 和 PendingSlot 哪一个不为零。
- 预算仍只有一个：关闭消息和两段 drain 共用进入时的 5 s deadline。

## 5. 测试工作

- 正常退出带盘：进程 1 s 内消失；设备立即 open；无残留磁盘；新 CLI 建盘成功。
- 强杀带盘：进程在预算内回收；设备立即 open；无残留磁盘。
- 关闭消息阻塞：临时让 miniport 的 `RemoveAllDisks` 延迟 30 s，确认 KMDF 在 5 s
  超时后完成收尾；进程可回收；设备处于 abandoned 状态；记录恢复方式。
- 看门狗：挂起应用 10 s 以上，会话关闭，新会话可打开。
- 回归：STOP 干净弹出、5 s 排水超时、ack 丢失。
- 构建：SCSI/KMDF Release 0 警告。

## 6. 开发原则

按 [`development-principles.md`](../development/development-principles.md) 的九条，
逐条写本轮剩余工作的约束。

### 1. 极简核心原则

- 只改关闭消息的等待方式和超时后的收尾；不改协议、不加线程、不加配置项。
- 超时预算沿用现有 5 s，不新增第二个超时常量。
- 正常路径不增加额外系统调用或等待；有界发送只在超时分支产生行为差异。

### 2. 激进更新原则

- 关闭消息从无界发送换成有界发送，不保留旧的无界关闭调用。
- 删除“清理必须等 miniport 返回”的假设；超时后直接 abandon。
- 不保留只在正常退出启用的信任分支。

### 3. 单一来源原则

- 关闭选举仍只认 `State`；预算只在进入时计算一次。
- “不再接收新提交”只认 miniport 的 `ControlEndpointClosing`。
- 超时后的请求完成只走现有 `ControlForceCompleteAsyncSlotRequest`。

### 4. 边界检查原则

- 关闭消息的超时只在一个发送函数里处理；其他同步命令不受影响。
- 超时返回后不再调用任何依赖 IRP 结果的代码。
- IO_STATUS_BLOCK/缓冲的释放只在完成路径或超时路径二选一，避免双重释放。

### 5. 结构重构与层次依赖原则

- 有界发送放在 `transport/miniport`，关闭编排留在 `session/`；不新建模块。
- 不把 IRP 生命周期细节泄露给 session 层，session 只看到 `STATUS_TIMEOUT`。

### 6. 删除优先原则

- 删除 `ControlSessionCleanup` 对无界发送的直接依赖。
- 删除超时后仍然等待 drain 的旧逻辑。
- 清理失效的注释和测试用例。

### 7. 测试覆盖原则

- 覆盖正常退出、强杀、关闭消息阻塞、看门狗四个入口。
- 覆盖超时后的设备复位和新会话打开，不只验证进程消失。
- 回归 STOP 弹出和排水超时。

### 8. 文档跟随实现原则

- `io-lifecycle.md` 的会话销毁写清三种入口、5 s 预算和超时语义。
- progress 记录本轮实测耗时和残留现象，不写未验证的结论。

### 9. 语言风格原则

- 沿用 session、slot、owner、in-flight、endpoint、abandon 等术语。
- 注释写执行者、动作、结果，例如“关闭消息超时后 owner 直接进入 abandon”。
- 失败语义直接写“设备保持半关闭，需要 reconfigure”；不用比喻词。
