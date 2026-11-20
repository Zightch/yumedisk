# KMDF 会话关闭与客户端终止

状态：待实现。

执行同时遵循：

- [`docs/development/development-principles.md`](../development/development-principles.md)
- [`docs/development/workflow.md`](../development/workflow.md)
- [`docs/development/runtime-structure.md`](../development/runtime-structure.md)
- [`docs/progress/README.md`](../progress/README.md)

## 1. 目标要求

1. **单一关闭路线**：正常退出、看门狗超时、进程被强杀三种情况走同一个关闭函数。
   正常退出是这条路线上的快路径，不做任何额外等待或清理。
2. **正常退出不变慢**：健康 miniport 上 `exit` 仍然是毫秒级：关闭消息完成所有
   slot，两个计数直接归零，不进入强制路径。
3. **强杀可回收**：进程被终止后，KMDF 完成自己持有的请求、关闭 miniport 句柄，
   文件对象能够关闭，系统能回收进程；不需要重启设备或 VM。
4. **看门狗覆盖终止**：心跳超时和句柄关闭都触发同一关闭路线；看门狗不再在 drain
   之前被停掉，也不在定时器回调里无限等待。
5. **关闭有界**：整个关闭过程共享一个预算（建议 5 s）。超时后记录诊断、完成剩余
   请求、标记 runtime 为 abandoned，不再等待。
6. **无迟到回调风险**：关闭返回后 miniport 不再回调该会话的 owner；不能出现
   KMDF 池对象释放后又被 miniport 调用。
7. **不改协议**：不新增控制命令、不改 `YUMEDISK_MESSAGE`、不改 STOP 握手。
8. **保留现有行为**：挂载、弹出、5 s 排水、ack 丢失处理都不变。

## 2. 当前现状

- 进程终止关闭控制设备句柄后，`ControlEvtFileCleanup` → `ControlSessionCleanup`
  （`session.c:360`）依次执行：停看门狗、`RemoveAllDisks(close)`、
  `ControlSessionDrainInFlightIo`、`ControlTransportRuntimeStop`、
  `ControlSessionDrainPendingSlots`、关 miniport 句柄。
- `ControlSessionDrainCounter`（`session.c:155`）无超时等计数归零；
  `ControlSendMiniportBuffer` 的 `ZwWaitForSingleObject` 也无超时。
- 看门狗 10 s（`session.c:7`），只在文件对象还开着时运行；文件清理第一步
  `WdfTimerStop(..., TRUE)` 把它停掉，所以强杀路径用不上看门狗。
- 看门狗自己的收尾复制了同一套无界 drain，卡住时会把定时器线程一起占住。
- miniport 的 `RemoveAllDisks(close)` 先完成 pending、再清
  `ControlCompletionRoutine`（`control.c:255`）；应用并发提交的 slot 可能落在
  清扫之后、清空之前，成为永远不会完成的 owner。
- 直接端点的完成回调使用提交时保存的 owner 回调（`slot.c:120`），所以清空全局
  回调字段不能撤销已提交 owner 的回调。
- KMDF 的 slot 池只有 FreeList，没有活动请求表；无法在超时后遍历并完成所有
  在途请求。
- 观察到的症状：强杀后进程卡在终止态，互斥量、exe 和设备句柄不释放，只有重启
  KMDF 设备（设备不处于待重启配置时）或重启 VM 能清掉。

## 3. 工作内容（按顺序）

1. **miniport 关闭契约**：`ControlEndpointLock` 下增加 `Closing` 状态；拒绝新
   slot 提交；`RemoveAllDisks(close)` 在锁内置位并取走回调，然后完成所有 owner，
   最后清空端点、复位 session。关闭返回后不再有任何 owner 回调。
2. **KMDF 统一关闭函数**：新增 `ControlSessionClose(Context, Source)`，包含关闭
   选举、共享 deadline、关闭消息、两个 drain、关句柄、置 Closed、发
   `CloseDoneEvent`。`ControlSessionCleanup` 和看门狗都调用它。
3. **活动请求表**：`CTRL_TRANSPORT_RUNTIME` 增加活动 slot 请求链表；借出时插入，
   归还时移除。超时路径遍历该表，强制完成并计数。
4. **强制收尾**：deadline 到期后，完成活动请求、标记 runtime abandoned、不再把
   对象还回池、不再释放池；关闭 miniport 句柄，记录诊断。正常路径不进入这里。
5. **看门狗接入**：超时后走统一关闭函数；不再在关闭前复制一套 drain；定时器
   回调只负责触发，不做无界等待。
6. **正常退出验证**：确认统一路线在健康路径上仍复用原有步骤，测量 `exit` 耗时
   没有明显变化。
7. **文档**：`io-lifecycle.md` 的会话销毁一节补充单一关闭路线与超时语义；
   progress 记录强杀、看门狗和正常退出的验证结果。

## 4. 实现细节

### 关闭选举

- `CTRL_FILE_CONTEXT.State` 是唯一选举点：
  - `Active → Closing` 用 `InterlockedCompareExchange`，成功者是 owner；
  - 失败时如果已经是 `Closing`，等待 `CloseDoneEvent`（受同一 deadline 约束）；
  - `Closed` 直接返回。
- `Source` 只用于诊断，不改变流程：`NormalClose`、`Watchdog`、`ForceClose`。
- owner 负责到底：关闭消息、两个 drain、关句柄、置 Closed、发事件。
- 非 owner 不重复发 `RemoveAllDisks`，也不停 runtime。

### 共享预算

- owner 进入时取一次 `deadline = now + 5 s`。
- `ControlSendMiniportBuffer` 的关闭消息仍是无超时等待；它由 miniport 契约保证
  返回。若 miniport 已失效，由外层超时后的强制路径兜底，但本轮的同步 IOCTL
  超时改造不展开（见“不做”）。
- `ControlSessionDrainInFlightIo`、`ControlTransportRuntimeStop`、
  `ControlSessionDrainPendingSlots` 都只等 deadline 的剩余时间。
- 超时后不再尝试第二轮 drain，直接强制收尾。

### miniport 关闭契约

- `ControlEndpointLock` 保护一个新字段 `ControlEndpointClosing`。
- `DiskSubmitControlCommand`：锁内看到 Closing 返回 `STATUS_DELETE_PENDING`；
  否则和现在一样快照 owner 的回调/上下文/token。
- `DiskHandleRemoveAllDisks(close)`：
  1. 锁内置 `ControlEndpointClosing = 1`，把 `ControlCompletionRoutine` 取到本地，
     清空全局字段；
  2. 解锁后 `DiskDeactivateTarget` + `DiskCompleteAllPending`，所有 owner 用本地
     保存的回调完成；
  3. 复位 `CurrentSessionId` 和 `NextEventId`。
- 关闭返回后的不变量：
  - 没有 owner 还持有该会话的回调；
  - 新的直接提交一律失败；
  - `PendingSlotCount` 必然能归零。
- 删除 `DiskHandleAttachControl` 里“死掉客户端的 slot 状态无所谓”的假设，改为
  由关闭契约负责。

### KMDF 活动请求表

- `CTRL_TRANSPORT_RUNTIME` 增加 `ActiveList` + `ActiveListLock`；
- `ControlTransportRuntimeAcquireSlotRequest` 成功后插入；
- `ControlTransportRuntimeReleaseSlotRequest` 从表中移除后再回 FreeList；
- 强制收尾遍历 `ActiveList`：
  - 对仍有 `WDFREQUEST` 的对象调用 `WdfRequestCompleteWithInformation(..., STATUS_CANCELLED, 0)`；
  - 扣减 `PendingSlotCount` / `InFlightRequestCount`；
  - 标记对象 abandoned，不回池、不释放池。
- 池对象和 runtime 的生命周期仍挂在 `WDFFILEOBJECT` 上；abandoned 路径只泄漏
  有界内存，不做二次释放。

### 看门狗

- `ControlEvtSessionWatchdogTimer` 超时后只做：
  1. 检查 `MiniportHandle`、`SessionId`、`State`；
  2. 调用 `ControlSessionClose(Context, Watchdog)`；
  3. `WdfTimerStop(FALSE)`。
- `ControlSessionClose` 内部有界，所以定时器线程不会被永久占用。
- `ControlSessionCleanup` 不再先 `WdfTimerStop(TRUE)` 再 drain；它参与同一选举。
- 心跳阈值仍是 10 s，关闭预算 5 s 独立计算；看门狗路径的最坏耗时是 15 s 量级，
  正常退出路径只有关闭本身。

### 不做

- 不给所有 WDFREQUEST 加 `WdfRequestMarkCancelable`：本轮用 miniport 关闭契约
  覆盖常驻 slot，改动面最小。
- 不改同步 miniport IOCTL 的超时：`IO_STATUS_BLOCK` 和输出缓冲需要改成堆分配并
  活到 IRP 完成，单独一轮处理。
- 不改 STOP 握手、排水位和 ack 语义。

## 5. 测试工作

- 正常退出：CLI 挂载 1 个盘后执行 `exit`，进程在 1 s 内消失；互斥量和 exe 句柄
  释放；下一次启动立即成功；关闭耗时与改动前同一量级。
- 强杀带盘进程：保持 event slot 挂起时强杀，进程在数秒内完全退出；不需要重启
  设备或 VM；新进程能立即打开会话。
- 强杀时有未完成写：写按失败完成，进程退出，盘不残留。
- 看门狗：挂起应用超过 10 s，会话被关闭；应用后续调用失败；新会话可打开。
- 强制路径：用临时阻塞点卡住 `RemoveAllDisks` 或 drain，确认 deadline 到期后
  能完成剩余请求、记录诊断、进程仍可退出；没有重复完成或 bugcheck。
- 回归：系统弹出干净路径（接管 0 条）、5 s 排水超时、ack 丢失处理。
- 构建：SCSI/KMDF Release 0 警告；Rust 测试不新增失败。

## 6. 开发原则

按 [`development-principles.md`](../development/development-principles.md) 的九条，
逐条写本轮约束。

### 1. 极简核心原则

- 只改关闭路径和端点提交契约；不新增控制命令、不改协议、不加线程。
- 只有一个关闭函数，正常退出、看门狗、强杀共用；不按来源复制分支。
- 不引入配置开关；5 s 预算是常量，先做通再评估是否可调。

### 2. 激进更新原则

- 删除看门狗里复制的一套 drain，删除 `ControlSessionCleanup` 里的重复流程，
  全部收敛到 `ControlSessionClose`。
- 删除 drain 前的 `WdfTimerStop(TRUE)` 旧顺序，不保留开关。
- 不保留“死掉客户端的 slot 状态无所谓”的旧假设。

### 3. 单一来源原则

- 关闭选举只认 `State`；关闭权只属于一个 owner。
- “不再接收新提交”只认 miniport 的 `ControlEndpointClosing`。
- 活动请求表是强制收尾的唯一遍历来源；计数器只用于诊断和等待。
- 正常路径和强制路径共用同一个关闭函数，不各自维护一套结束状态。

### 4. 边界检查原则

- 关闭选举只在进入时做一次；deadline 只计算一次。
- miniport 在 `DiskSubmitControlCommand` 一个入口拒绝新提交。
- 请求完成只走现有 `ControlCompleteAsyncSlotRequest`；强制收尾复用同一函数，
  不新增第二套完成逻辑。
- 迟到回调由 token 和 Closing 状态共同挡住，两者都只在一个地方判断。

### 5. 结构重构与层次依赖原则

- 不新建目录或模块：关闭编排留在 `session/`，活动表留在 `transport/`，
  端点契约留在 `control/`。
- 允许把 `ControlSessionClose` 拆成选举、关闭消息、drain、收尾几个静态函数，
  不引入中间层。
- 调用关系保持 `control → session → transport`，不让 transport 反向依赖 session
  的关闭策略。

### 6. 删除优先原则

- 删除 `ControlSessionDrainCounter` 的无超时循环，改为带 deadline 的等待。
- 删除看门狗回调里的重复关闭代码。
- 删除 `ControlSessionCleanup` 中“先停看门狗再 drain”的旧顺序。
- 删除已不再成立的注释和假设，不保留“旧路径仍然可用”的双轨。

### 7. 测试覆盖原则

- 覆盖四个窗口：正常退出的延迟、强杀带盘、强杀带未完成写、看门狗超时。
- 额外覆盖强制路径：deadline 到期后的完成、诊断和进程回收。
- 回归 STOP 弹出与 5 s 排水，确认改动没有碰到握手逻辑。
- 清理失效的旧用例和旧注释，不留下验证历史行为的测试。

### 8. 文档跟随实现原则

- `docs/protocols/driver-app/io-lifecycle.md` 的会话销毁一节改写为单一关闭路线，
  写清正常、看门狗、强杀三种入口和 5 s 预算。
- `docs/progress/` 当天文件记录三种入口的实测结果和耗时。
- 本 TODO 完成后删除已完成条目，只保留未完成项。

### 9. 语言风格原则

- 沿用现有术语：session、slot、event slot、owner、in-flight、endpoint、drain。
- 注释写执行者、动作、结果，例如“owner 发出关闭消息，miniport 完成所有 owner
  后才清端点”。
- 失败语义直接写“超时后完成剩余请求并标记 abandoned”；不用“收口”“护栏”
  一类比喻词。
- 一段只讲一件事，不写历史过程，不复述上一句。
