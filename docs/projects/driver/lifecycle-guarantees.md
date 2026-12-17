# 驱动生命周期保证与设计取舍（YumeDiskKMDF / YumeDiskSCSI）

本文只描述两个驱动自身承诺什么、每个等待由谁保证前进、以及为什么这样设计。
AppKernel 及以上需要什么不在本文范围内。结构与等待的通用模型见 [model.md](./model.md)。

判据来自[开发原则 · 极简核心](../../development/development-principles.md)：

- 保证是单向的：上游向下游保证环境，下游不为上游的失败做防御；
- 下游可能出错，上游必须承受；
- 例外只覆盖跨不可控边界的通信（网络、远端介质），且不向内传染。

## 1. 驱动只承诺三件事

1. **受理即确定。** 命令进来，要么当场给出确定结果，要么明确拒绝；不存在"先收下、可能永远不完成"。
2. **受理即有界完成。** 一旦受理，驱动自己负责推进到成功、取消或硬件错误三者之一。边界是驱动自己能推进的部分：建盘在报告 PDO 之后等子适配器启动不在承诺内（见 §1.1）。
3. **拒绝只有三种理由**：参数非法，承诺资源不可用（内存不足 / 没有空盘行 / 句柄冲突 /
   section 不可用 / 盘行或单元正被另一个事务持有），或会话已关闭。被拒时命令没有产生
   任何副作用。

对应地，驱动内部**不做**：超时完成、内部重试、补发、延迟事件、去重标志。

### 1.1 建盘窗口：PDO 创建之后

KMDF 对建盘只负责到"把子适配器的 PDO 报告给 PnP、让它出现在设备树里"这一步。从 PDO 创建成功到子适配器（SCSI miniport）自己上报启动结果，这个窗口里 KMDF **不做任何承诺**：

- 不读、不轮询任何 devnode 状态（`DEVPKEY_Device_DevNodeStatus`、`DEVPKEY_Device_ProblemCode` 都不碰）；
- 不处理驱动签名、驱动镜像加载失败、设备被禁用、系统要求重启等外部因素；
- 没有超时、没有重试、没有备用探测路径；
- 子适配器上报"启动成功"（`UnitState=Creating`）→ KMDF 把盘行标成 `Configuring`、记 FDO
  和启动上报里的控制端点，继续 ConfigureUnit；上报"启动失败"→ 按失败回滚；
- 没有任何上报 → `KeWaitForSingleObject(StartEvent)` 一直等下去。

PDO 创建之后、SCSI 子驱动起来之前，不管发生什么，都是外部不可控因素，由用户自行解决（重装驱动、修签名、重启、查环境）。KMDF 的活性承诺从子适配器自己的上报开始，到冷拔或关闭结束。

这条边界也说明"驱动只承诺三件事"里的"有界完成"为什么不覆盖这里：建盘命令在报告 PDO 之后把推进权交给了另一个驱动实例，KMDF 不是它的上游，不能替它保证。

## 2. 逐操作：谁推进、谁保证

| 操作 | 执行体 | 完成条件 | 拒绝条件 | 谁保证完成 |
| --- | --- | --- | --- | --- |
| 打开会话（`ControlEvtFileCreate`） | KMDF 同步 | 会话进入 Active | 已有应用会话（`SHARING_VIOLATION`）；内核打开只用于启动上报，不建会话 | KMDF 自己 |
| 心跳 | KMDF 同步 | 更新 `LastHeartbeat`、重挂看门狗后应答 | 会话未就绪 | KMDF 自己，不转发 SCSI |
| QueryKmdfInfo | KMDF 同步 | 读 KMDF 缓存 | — | KMDF 自己 |
| CreateDisk | KMDF 建盘事务（调用线程）→ 子适配器启动上报（≤30 秒）→ 确认端点/配置单元/提交监视 → 等 PrepareReady（≤30 秒）→ 记录决定、发布 Ready 并完成 PrepareReady → 完成响应 | 盘行进入 `Ready`；`CreateDisk` 成功响应在 `PrepareReady` 完成之后 | 会话关闭 / 参数非法 / 句柄冲突 / section 不可用 / 子设备上报失败或版本/端点不等 / PrepareReady 失败、取消或超时 | KMDF + 子适配器；PDO 之后的上报见 §1.1 |
| RemoveDisk | KMDF 冷拔事务（调用线程；`RemoveUnit` 直连 `SubmitRoutine`，不排 StorPort 队列） | 单元停止、系统 READ/WRITE SRB 以 `CANCELLED` 完成、端点摘除、子设备消失、盘行释放；`RemoveUnit` 返回时本单元 flush/eject 作业已全部结算 | 会话 `Closing` / `Closed` → `STATUS_DELETE_PENDING`；会话 `Broken`（含 `Invalid`）→ `STATUS_DEVICE_NOT_READY`；盘行不存在 → `STATUS_NOT_FOUND`；盘行在 `Starting`、`Configuring`（建盘事务进行中）、`Removing` 或冷拔中 → `STATUS_DEVICE_BUSY` | KMDF + SCSI；按每盘状态受理 |
| RemoveAllDisks | KMDF 逐盘冷拔 | 本调用声明并接管的盘释放、各自子设备消失 | 会话关闭 | KMDF + SCSI；不受全局队列影响，`Starting`/`Configuring`/被其他事务持有的盘留给该事务或关闭；返回首个真实失败 |
| 系统移除（PnP SRB / `HwUnitControl`） | SCSI 单元拆除 | 单元清空、挂起监视完成、总线变化；Preparing 时先等 PrepareReady 结果 | — | SCSI；调用方 PASSIVE 同步完成 |
| 外部停止（PnP 移除/禁用子适配器） | SCSI 适配器停止 → 单元监视失败完成 | KMDF 生成 `DeviceRemoved` 并释放盘行 | — | 平台 + KMDF；被推迟到重启时只有 broken |
| NotifyDataChanged | KMDF 直连同步转发 | miniport 成功 | 盘不可见 / 单元不在 Ready | KMDF + SCSI 同步路径 |
| ReadBatch / WriteBatch | KMDF slot → SCSI 单元 → 页路径 page worker 或宿主媒体 | 页路径由单元 page worker 异步完成；槽路径宿主完成拷贝并回 ack | 盘不可见 / 单元不在 Ready / 写被拒绝 | 页路径 SCSI 自己；槽路径 **宿主媒体**（跨不可控边界，见 §4.6） |
| EventSlot | 会话级事件通道（`POST_EVENT_SLOT`，KMDF 本地） | 宿主交付事件或取消 | 会话已停止 | KMDF 在关闭时取消挂起提交、清 `EventPending` |
| CancelSlot | SCSI 同步 | 从队列摘除或标记取消 | — | SCSI 自己 |
| StopResponse | KMDF 校验，SCSI 提交 | 同意时等单元锁内裁决，拒绝或失败直接回执 | 无等待者 / attempt 不匹配 / 过期 / 提交取消 | KMDF + SCSI |
| 弹出（START STOP UNIT） | SCSI 单元受理 + flush worker（`StopRoutine` 反向回调），成功后 KMDF finalize work item 走 `ControlDiskTeardown` | 排空 + 接管 ack 或 5 + 3 秒；成功 ack 后 sweep 读/写队列和 posted 批、撤销该盘槽 owner，再 `DeviceRemoved` / 子设备移除；失败保留设备 | `Terminated` → 直接成功；`Creating` / `Preparing` / `Removing` 或已有 `EjectPending` → `SRB_STATUS_BUSY` | SCSI + KMDF（发起方等应答方，见 §4.9） |
| 适配器停止 | `HwFreeAdapterResources` | Prepare worker 退出 + flush worker 停 + page worker 退出（若已启动）+ 单元清空 | — | SCSI 自己 |

## 3. 等待清单：每个等待的上游是谁

| 等待 | 位置 | 等谁 | 谁保证前进 | 不成立时 |
| --- | --- | --- | --- | --- |
| 控制操作准入 | `ControlSessionBeginOp` | 无（只做状态双读 + 计数） | 不适用 | — |
| 建盘子适配器启动 | `ControlDiskCreate` 等 `StartEvent` | 子适配器自己上报 | 子适配器在 `HwInitialize` 末尾上报（见 §1.1） | 无上报就一直等：外部因素，KMDF 不兜底 |
| 建盘 PrepareReady | SCSI 常驻 Prepare worker 发可挂起的 `PrepareReady`；KMDF `ControlDiskCreate` 最多等 30 秒 `PrepareArriveEvent`，到达后发布 Ready、完成 `PrepareReady` 请求，再回复 CreateDisk | KMDF 建盘线程与 SCSI worker | worker 送达请求；关闭/回滚/child 消失/盘行释放也会 signal | 请求依赖总线 IOCTL 通道，不可用时最多等 30 秒后回滚；关闭/移除会主动唤醒 |
| PnP 移除等 PrepareReady | SCSI PnP/UnitControl 路径 | PrepareReady 结果 | Prepare worker 在结果落地（成功先发总线变化）后 signal；适配器停止也 signal | 无界（可控域，没有超时） |
| Prepare worker 停止 | `YdPrepareStop` | Prepare worker | 置 `PrepareStop` 并唤醒 worker；worker 看到后不再访问单元，置 `PrepareExited` 后退出 | 适配器停止路径等 `PrepareExited`（可控域，没有超时） |
| 建盘映射 | `ControlSectionReference` / 单元配置 | 内核 | 映射必然返回 | 硬挂 |
| 删盘等提交引用 | `ControlDiskColdRemove` | `SubmitRoutine` 的返回路径（槽命令与同步控制命令共用） | 各自完成时递减 | 驱动 bug 时硬挂（可控域） |
| 删盘等单元监视 | `ControlDiskColdRemove` | SCSI 单元 | RemoveUnit/PnP/卸载都会完成监视 | 驱动 bug 时硬挂 |
| 删盘等子设备消失 | `ControlDiskColdRemove` | PnP | 子设备清理回调 | PnP 推迟移除时停在等待（外部时序） |
| 关闭 owner 选举 | `ControlSessionClose`（`SessionLock` 内选举） | 无 | — | 后到者等 `CloseDoneEvent`（所有构建无界） |
| 关闭等控制操作 | `ControlSessionWaitOps` | 每个控制事务的结束路径 | 状态先翻 `Closing`，后续事务不再进入 | 无界（no-return） |
| 关闭等子设备 | `ControlDiskColdRemove`（逐行等 `ChildGoneEvent`） | PnP 子设备清理 | 子设备逐个释放 | 无界（no-return） |
| 关闭等通知引用 | `ControlSessionWaitPollRefs` | 磁盘接口通知回调 | 回调返回时递减 | 无界（no-return） |
| 关闭排空运行时 | `ControlRuntimeWaitDrained` | 槽完成 / 同步命令完成 | 关闭前单元已停、端点已摘，所有 owner 都会完成 | 无界（no-return） |
| 打开失败收尾 | `ControlSessionOpen` 失败路径 | 内存分配 | 同步完成 | 同步完成，不持锁 |
| 心跳线程 join | `AkSessionBeginClose`（AppKernel） | 心跳线程 | KMDF 心跳处理同步返回 | 有界 |
| 读写 SRB（槽路径） | SCSI 单元队列 | 宿主媒体 | 宿主/远端 | 跨边界，允许无限（§4.6） |
| 数据面空闲（读/写/页写） | `YdUnitWaitDataIdle` | 驱动自己的 sweep、排水片段和 page worker | job 进入 `DoneJobs` 时递减 `Reads`/`Writes`；锁外拷贝完成时发进度；page worker 完成页写 | 硬挂（可控域，没有 deadline） |
| page worker 退出 | `YdPageStop` / `YdUnitTearDown` | page worker | 单元置 `Removing`、标记队列 Aborted、唤醒 worker | worker 自己取消未执行请求并退出 |
| flush 排空 | `YdWaitDrained`（`YdExecuteFlush`） | 宿主 ack / 排水 / page worker 完成 | 写结算与 worker 完成路径发 `FlushProgress` | 30 秒到期按失败完成（§4.10） |
| DIRECT ACK 拷贝排空 | `YdWaitDrained` | 驱动自己的拷贝 | 拷贝结束时发 `FlushProgress` | 硬挂（可控域，没有 deadline） |
| 弹出排水 | `YdWaitDrained`（`ControlSessionRequestStop`） | 宿主 ack / 排水 / 页拷贝 | 同上 | 5 秒到期按弹出失败完成 |
| 弹出接管 ack | `ControlSessionRequestStop` | 应用 | 应用回 `StopResponse` | 3 秒到期按弹出失败完成，设备保留、清 `EjectPending` 并重新开门 |
| flush worker 停止 | `YdFlushStop` / `YdUnitTearDown` | flush worker | 单元置 `Removing`、置 abort、唤醒 worker | 不做兜底：worker 自己取消作业并退出 |

## 4. 设计取舍

### 4.1 删掉 per-target 栅栏和全局控制器队列，改成每盘控制路径

**原来**：每个 target 一个 `LifecycleBusy`，CAS 抢、显式放；后来改成每 adapter 一条
全局作业队列 + 单控制器线程。两者都把不同盘的生命周期绑在同一条串行资源上。

**现在**：每块盘一个 KMDF 盘行、一个 SCSI 子适配器、一个单元。控制事务在自己的调用
线程上完成会话准入和盘行状态转移；同一 `DiskHandle` 的并发由盘行阶段（`Starting` /
`Configuring` / `Ready` / `Removing`）加 generation 认领，SCSI 侧再由每 adapter 的生命周期互斥串行化 Configure /
Remove。没有全局队列，也没有控制器线程；一个盘映射慢不会挡住另一个盘的删除或
弹出。

**取舍**：控制路径不再有"统一执行者"这个单点，但每块盘的等待方就是它自己的事务，不再
等别人释放队列。跨盘共享只剩会话级的操作计数、事件 fan-in 和子设备列表，它们都不在
数据面热路径上。

### 4.2 按盘控制，不按 target 分片

**取舍**：每块盘一个子适配器本身就是分片；同一会话的盘之间不共享 SCSI 队列、单元锁或
flush worker。KMDF 侧共享的会话锁只保护表/状态，不跨 miniport 调用或 PnP 等待。

### 4.3 冷拔和弹出：不受全局队列影响，由每盘/每单元状态决定

删盘、删全部、系统移除和安全弹出都不排全局"生命周期队列"，因此不存在"队列非空就让
调用方重试"的语义；但受理仍按目标自己的状态判断。

- `RemoveDisk`：盘行已在 `Removing` / 冷拔中，或仍处于 `Starting` / `Configuring`（建盘事务持有）时返回
  `STATUS_DEVICE_BUSY`；其余情况直接进入该盘的拆除事务。
- `RemoveAllDisks`：逐盘处理，不受全局队列影响；`Starting` / `Configuring` 或已被其他事务持有的盘留给
  该事务或关闭收尾，不参与本次删除；其余盘逐个冷拔，返回值是首个真实失败，单个盘的
  `STATUS_DEVICE_BUSY` / `STATUS_NOT_FOUND` 不覆盖成功。
- 安全弹出：只有单元 `Ready` 且没有 `EjectPending` 时才进入弹出流程；`Terminated` 直接成功；
  `Creating` / `Preparing` / `Removing` 或已有弹出在跑时返回 `SRB_STATUS_BUSY`。

Create 的拒绝仍是确定的：参数非法、`DiskHandle` 与现有盘行或未消费事件记录冲突、
没有空行、section 不可用、会话关闭中。拒绝时盘行和单元都没有副作用。

### 4.4 系统移除 / 安全弹出：SRB 所有权在端口驱动

系统移除由 PnP/UnitControl 直接触发单元拆除；安全弹出由 CDB 进入单元的弹出受理（是否
受理由单元状态决定，见 §4.3）。两条路径都不经过全局队列，也不需要"队列为空才受理"。

拆除必须在 PASSIVE 上做（停 flush worker、解映射视图、等页拷贝归零），不能在
`HwStartIo` 里同步完成；因此系统移除 SRB 会由单元拆除路径持有到收尾完成。单元处于
`Preparing` 时，系统移除不完成 PnP SRB，先等 PrepareReady 结果（`PrepareDoneEvent`）：
成功则单元先 `Ready` + 总线变化，再按待处理移除收尾；失败/取消则直接 `Terminated`。
SCSI 的 PrepareReady 发送失败一次即终态、不补发失败通知：总线 IOCTL 通道整体不可用时
KMDF 收不到请求，建盘线程停在等待，由关闭会话/移除设备收尾（环境/上游窗口，不设超时，
也不加 UnitWatch 失败出口）；SCSI 侧的 PnP 移除仍因单元已 `Terminated` 而继续。
安全弹出是两段：单元受理并记录 attempt 与水位，flush worker 排空（5 秒）、投
`StopRequest`、等 `StopResponse`（3 秒）。SCSI 提交 `Removing` 后才成功完成同意答复，再 sweep
读/写队列和 posted 批，以 `CANCELLED` 完成残留系统 SRB 与槽 owner；KMDF 在 watch
成功后的 finalize work item 经 `ControlDiskTeardown` 从等 `SubmitRefs` 进入拆除流水线，
撤销该盘槽 owner、`Detach`、关闭端点，再交付 `DeviceRemoved` 并移除子设备（顺序见
[`close-invariants.md` §2.1](../../protocols/driver-app/close-invariants.md#21-拆除顺序单一来源)）。
失败/超时保留设备，清 `EjectPending` 并重新接受新写，不取消、不拆除；关闭 / 强杀
不等 ack，直接冷拔。

`HwUnitControl` 的移除分支是同步回调，单元拆除在调用线程上完成后返回。

### 4.5 控制命令没有超时

KMDF 发给 SCSI 的控制命令**没有超时**：所有控制命令直连子适配器启动上报交出的 `SubmitRoutine`，在调用线程上同步返回；没有事件等待，也没有期限。给它配"万一不回话"的上限等于把内部的猜测固化成行为。

控制命令不再经过 StorPort，`IOCTL_SCSI_MINIPORT` 的 `SRB_IO_CONTROL.Timeout` 随控制路径一起删除。数据 SRB 的超时是端口驱动的平台行为，驱动不依赖它做活性判断。

### 4.6 读写 SRB 允许无限

读写等的是宿主媒体，而宿主媒体可能是远端介质——这是"跨不可控边界"的例外。驱动不为它设上限；活性靠心跳，回收靠关闭会话。

这条同时说明：数据面不需要超时，控制面不需要超时，**两者都不该由驱动自己发明时间**。

### 4.7 debug 预算已删除

debug 阶段预算（cleanup/in-flight/slot/runtime stop/detach 各自的检测窗口）和配套的关闭故障快照、故障注入已经在 2026-12-06 一并删除。

理由是它们让 debug 的行为偏离 release 的等待语义：debug 超时后返回，owner 却还在使用同一个 file context，而框架此时已经可以删除对象——这是一条释放后使用路径。删掉之后，debug 与 release 在关闭路径上完全一致：等到结清，或者硬挂。

排查手段不再由驱动提供；需要现场时用调试器或转储。

### 4.8 打开失败路径不持锁

失败时这个 file context 从未进入 Active：SessionId 已经生成但没有对外可见，端点没挂、watchdog 没启动、独占打开还没有第二个持有者。此刻没有其他线程能访问它，加锁保护的是一个没有读者的临界区——而持锁等 miniport 应答会让之后所有需要这把锁的路径一起停住。

### 4.9 弹出接管确认的 3 秒是必要行为，不是兜底

弹出时 SCSI 要问宿主"还有没有要接管的数据"，等宿主回答。

判据是**等待方能不能强制让这个等待前进**：SCSI 没有任何办法让宿主开口——应用可能已经退出、事件线程已经停了、进程卡住了。它无法强制，就必须给自己一个确定结果，否则这次弹出没有终点。

所以 `ControlSessionRequestStop` 里等 `StopResponse` 的 3 秒属于"保证系统侧有确定结果"，不是兜底，**不再作为欠账追究**。

同样的判断也适用于 flush 的 30 秒和弹出排空的 5 秒：它们等的是**宿主 ack**，驱动无法强制宿主完成拷贝。

反过来才是禁止项：在驱动自己能强制的地方（例如自己的同步拷贝、自己的队列），还给等待配超时。这两者在代码里长得很像，区别只在"等待方能不能强制"。

### 4.10 flush 的 30 秒是保守值，不是系统的耐心

系统给 flush 的时间来自 SRB 的 `TimeOutValue`。对扩展 SRB，微软 disk 示例按 `TimeOutValue * 4` 填；`IoTimeoutValue` 默认 60 秒，于是系统对一次 flush 的耐心通常是 **240 秒**。

驱动自己用的是 **30 秒**。

**取舍**：30 秒远早于系统的 240 秒，所以不会出现"端口先判超时、我们再完成一次"的重复完成；代价是——一个本来 40 秒能完成的 flush 会被我们提前判失败，而系统本来愿意等。关机路径上这意味着可能丢数据。

这个数字是驱动自己发明的，按 §4 的判据它本来就该跟着 `Srb->TimeOutValue` 走（例如取其 80%）。本轮不动，先记在这里。

## 5. 现在还不符合原则的地方（已知欠账）

| 项 | 现状 | 为什么还没改 |
| --- | --- | --- |
| flush 的 30 秒 | 早于系统的 240 秒判失败 | 见 §4.10，应由 `Srb->TimeOutValue` 推导 |

页路径的锁外拷贝等在 rundown/页写计数上（`YdUnitWaitDataIdle`）**不是欠账**：驱动依赖的
就是系统页调度能力，页卡住属于网络/磁盘/系统故障，我们不在驱动里为它加超时或兜底。这与
极简核心的判据一致——数据库不会因为文件系统可能超时就去补各种重试和承诺。

## 6. 验证现状

当前安装与验收基线是组件版本 `0.1.2.2`（KMDF / SCSI 同号），2026-12-11 完成每盘独立
子适配器的集成验收，2026-12-12 完成建盘/删盘错误改走线协议头后的竞争类复测：

- SCSI / KMDF Release 0 警告 0 错误；VM 上只保留 KMDF 总线节点，三个驱动包均为
  `0.1.2.2`。
- 每盘一个 SCSI 子适配器：2 槽 + 1 页连续创建成功；槽读 20–22k IOPS/盘，页读
  56–62k IOPS/盘；安全弹出 `StopRequest → 应用 ack → DeviceRemoved`，另一盘不受影响。
- `normal-200`、`devid-reuse-200`、`session-close-200`、`system-eject-200`、
  `concurrency-add-remove`、`create-race`、`remove-race`、`close-remove-race`
  全部 `errors=0`；会话关闭 20 轮约 13 秒/轮。
- 临时 `0.1.2.3` SCSI 包验证版本不匹配：建盘以 `scsi-version-mismatch` 失败，恢复
  `0.1.2.2` 后建盘正常。
- 系统日志无 `disk` / `storport` 错误事件，无 bugcheck。

明细见 [2026-12-11 归档](../../progress/2026-12-11.md)。
