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
3. **拒绝只有两种理由**：参数非法，或资源被占（内存不足 / 适配器正在停止）。被拒时命令没有产生任何副作用。

对应地，驱动内部**不做**：超时完成、内部重试、补发、延迟事件、去重标志。

### 1.1 建盘窗口：PDO 创建之后

KMDF 对建盘只负责到"把子适配器的 PDO 报告给 PnP、让它出现在设备树里"这一步。从 PDO 创建成功到子适配器（SCSI miniport）自己上报启动结果，这个窗口里 KMDF **不做任何承诺**：

- 不读、不轮询任何 devnode 状态（`DEVPKEY_Device_DevNodeStatus`、`DEVPKEY_Device_ProblemCode` 都不碰）；
- 不处理驱动签名、驱动镜像加载失败、设备被禁用、系统要求重启等外部因素；
- 没有超时、没有重试、没有备用探测路径；
- 子适配器上报"启动成功"→ 继续 Attach / ConfigureUnit；上报"启动失败"→ 按失败回滚；
- 没有任何上报 → `KeWaitForSingleObject(StartEvent)` 一直等下去。

PDO 创建之后、SCSI 子驱动起来之前，不管发生什么，都是外部不可控因素，由用户自行解决（重装驱动、修签名、重启、查环境）。KMDF 的活性承诺从子适配器自己的上报开始，到冷拔或关闭结束。

这条边界也说明"驱动只承诺三件事"里的"有界完成"为什么不覆盖这里：建盘命令在报告 PDO 之后把推进权交给了另一个驱动实例，KMDF 不是它的上游，不能替它保证。

## 2. 逐操作：谁推进、谁保证

| 操作 | 执行体 | 完成条件 | 拒绝条件 | 谁保证完成 |
| --- | --- | --- | --- | --- |
| 打开会话（`ControlEvtFileCreate`） | KMDF 同步 | miniport 打开 + 端点挂接成功 | 已有会话打开（`SHARING_VIOLATION`） | KMDF 自己；失败路径不持锁收尾 |
| 心跳 | KMDF 同步 | 状态检查通过并回包 | 会话未就绪 | KMDF 自己，不碰 SCSI |
| QueryKmdfInfo / QueryScsiInfo | KMDF 同步（QueryScsiInfo 转发 SCSI） | 读 KMDF 缓存 / 取 SCSI 应答 | — | KMDF 自己 |
| CreateDisk | SCSI 控制器线程（作业队列） | 映射 + 实例切换完成 | 控制器已停 / 参数非法；前置见 §4.3 | SCSI 控制器线程 |
| RemoveDisk | SCSI 控制器线程（作业队列） | target 去活 + 在途 I/O 结算完成 | 控制器已停；target 不在 `Ready` → `NOT_FOUND` | SCSI 控制器线程 |
| RemoveAllDisks | SCSI 控制器线程（作业队列） | 全部 target 去活 + 批量结算完成 | 控制器已停 | SCSI 控制器线程 |
| 系统移除（PnP SRB） | 队列为空时入队；否则 `BUSY` | 在途 I/O 结算 + `TargetRemoved` 交付 | 受理时队列非空 → `SRB_STATUS_BUSY` | 端口驱动重试（见 §4.4） |
| 系统移除（`HwUnitControl`） | SCSI 控制器线程（作业队列） | 同上 | 控制器已停 | SCSI 控制器线程；调用方 PASSIVE 有界等待 |
| NotifyDataChanged | KMDF 同步 | 转发 miniport 成功 | target 不可见 | KMDF + SCSI 同步路径 |
| ReadBatch / WriteBatch | KMDF slot → SCSI 队列 → 宿主媒体 | 宿主完成拷贝并回 ack | target 不在 Ready | **宿主媒体**（跨不可控边界，见 §4.6） |
| EventSlot | 会话级事件通道 | 宿主交付事件或取消 | 会话 / 适配器已停止 | 驱动在关闭 / 卸载时以 `CANCELLED` 完成挂起提交 |
| CancelSlot | SCSI 同步 | 从队列摘除或标记取消 | — | SCSI 自己 |
| AdoptStagingAck | SCSI 同步 | 唤醒等待中的弹出 SRB | 无等待者 / attempt 不匹配 | SCSI 自己 |
| 弹出（START STOP UNIT） | SCSI 控制器作业（第一段）+ flush worker（第二段） | 排空 + 接管 ack 或 5 + 3 秒 | 队列非空 → `BUSY`；非 `Ready` 三态见 §4.4 | SCSI 自己（发起方等应答方，见 §4.9） |
| 适配器停止 | `HwFreeAdapterResources` | worker 停 + 排队作业取消并完成 SRB | — | SCSI 自己 |

## 3. 等待清单：每个等待的上游是谁

| 等待 | 位置 | 等谁 | 谁保证前进 | 不成立时 |
| --- | --- | --- | --- | --- |
| 作业提交 | `YdControllerSubmitJob` | 无（队列无界，不等待） | 不适用 | — |
| 作业执行 | `YdControllerThreadRoutine` | 自己 | 控制器线程串行取队列 | — |
| `HwUnitControl` 等作业 | `YdAdapterUnitControl`（`YdAdapterSystemRemove`） | 自己的控制器线程 | 作业有界 | 硬挂（PASSIVE，可查） |
| 建盘子适配器启动 | `ControlDiskCreate` 等 `StartEvent` | 子适配器自己上报 | 子适配器在 `HwInitialize` 末尾上报（见 §1.1） | 无上报就一直等：外部因素，KMDF 不兜底 |
| 建盘映射 | `MmMapViewInSystemSpace` | 内核 | 映射必然返回 | 硬挂 |
| 拆盘等在途 I/O 完成 | `YdBeginTargetRemove`（`YdDataClose` / `YdEventClose` / `YdMediaStop`） | SCSI 模块 | 只做完成，不等待 | — |
| 关闭 owner 选举 | `ControlSessionClose`（`SessionLock` 内选举） | 无 | — | 后到者等 `CloseDoneEvent`（所有构建无界） |
| 关闭 in-flight / slot 排空 | `ControlRuntimeWaitZero`（`InFlightRequests` / `PendingSlots` / `ActiveSlots`） | SCSI 结算 | RemoveAll 已完成结算 | 无界（no-return） |
| 打开失败收尾 | `ControlSessionOpen` 失败路径 | miniport close / detach | SCSI 同步完成 | 同步完成，不持锁 |
| 心跳线程 join | `AkSessionStopHeartbeat`（AppKernel） | 心跳线程 | KMDF 心跳处理同步返回 | 有界 |
| 读写 SRB | SCSI 队列 | 宿主媒体 | 宿主/远端 | 跨边界，允许无限（§4.6） |
| flush 排空 | `YdWaitWithBudget`（`YdExecuteFlush`） | 宿主 ack | 写结算路径发 `FlushProgress` | 30 秒到期按失败完成（§4.10） |
| DIRECT ACK 拷贝排空 | `YdWaitWithBudget`（`CopiesBarrier`） | 驱动自己的拷贝 | 拷贝结束时发 `FlushProgress` | 硬挂（可控域，没有 deadline） |
| 媒体 worker 停止 | `YdMediaStop` | 媒体 worker | 缺页完成 | 不做兜底：依赖系统页调度（§5） |

## 4. 设计取舍

### 4.1 删掉 per-target 栅栏，换成控制器作业队列

**原来**：每个 target 一个 `LifecycleBusy`，CAS 抢、显式放。抢不到返回 `STATUS_DEVICE_BUSY`，把重试甩给上层；建盘把 `MmMapViewInSystemSpace` 圈在栅栏里，栅栏持有时间等于映射时间；系统移除拿不到栅栏就静默丢弃。

**现在**：每个 target 一个状态（`Empty / Ready / Removing`），生命周期操作是排进每 adapter 一条
**全局作业队列**的作业，由一条控制器线程串行执行。提交方等的是**自己作业的完成**，不是别人释放的锁。

**取舍**：多了一条控制器线程和一个作业队列，换来"等待方与被等待方不再互相依赖"。栅栏的语义是"持有者自己保证尽快释放"，而持有者由调用方决定，没人能约束；作业队列把这个责任收回到驱动内部。

### 4.2 单控制器线程串行，不按 target 分片

**取舍**：队列只有一条，一个慢 create 会挡住别的 target 的 remove。接受这个代价，因为生命周期操作不是热路径，而串行让"谁在执行"和"谁在等"彻底分开，没有跨 target 的锁序问题。真出现"一个盘映射慢拖住另一个盘弹出"再按 target 分片。

### 4.3 生命周期命令排队，BUSY 只留给系统移除 / 安全弹出

每 adapter 只有一条全局作业队列，不设长度上限；单控制器串行执行，同一时刻只有一个作业在跑。
异步作业（拆除等 `Terminated`、弹出等应用 ack）保持在队头，在它完成前控制器不取下一个作业。
提交方等自己的完成事件；内存不足时返回 `INSUFFICIENT_RESOURCES`（确定的拒绝，不是"稍后再试"）。

Create / Remove 不返回 `BUSY`：Create 在 `Empty` 执行、`TargetRemovedPending` 返回
`STATUS_DELETE_PENDING`、`Ready` 返回 `STATUS_OBJECT_NAME_COLLISION`、`Removing` 留队；
Remove 在 `Ready` 执行，其余返回 `STATUS_NOT_FOUND`。前置不会自行满足的作业直接确定失败，
不留队等死。

唯一的例外是系统移除 / 安全弹出：它们的 SRB 所有权在端口驱动手里，受理时队列非空就返回
`STATUS_DEVICE_BUSY` 让端口重试；队列为空才入队。

### 4.4 系统移除 / 安全弹出：队列空时排队并持有 SRB，队列非空时 BUSY

**依据**（官方文档原文）：Storport Queue Management —— *"If a miniport driver completes a request with a busy status (SRB_STATUS_BUSY or SCSISTAT_BUSY), the port driver will retry the request an indefinite number of times, until the request fails or is completed."*

**取舍**：控制器队列非空时返回 `SRB_STATUS_BUSY`，重试循环在端口驱动里。队列为空时把 SRB 交给
控制器作业持有；系统移除等数据 / 媒体报完 `Terminated` 再完成，安全弹出按下述两段作业完成。
拆除必须在 PASSIVE 控制器线程上做（停 worker、解映射视图、收聚合位），不能在 `HwStartIo` 里同步完成。
这是系统移除与安全弹出仅有的"持有 SRB 到稍后完成"的路径。

安全弹出是两段作业：第一段控制器做状态转移（取 attempt 与 flush 水位），第二段 flush worker
排空（5 秒）、投 `StopPending`、等 `AdoptStagingAck`（3 秒）。成功后 `EjectPending` 保留到
target 被移除或重置。弹出在非 `Ready` 时三态收口：`Empty` 且有未消费的 `TargetRemoved` →
成功；`Empty` 且无 → `STATUS_DEVICE_NOT_CONNECTED`；`Removing`（此时队列非空）→ `BUSY`。

`HwUnitControl` 的移除分支是同步回调、无法让端口驱动重试，只能提交作业并在 PASSIVE 有界等待。

### 4.5 删掉控制命令的超时，保留 SRB Timeout

KMDF 发给 SCSI 的控制命令**没有超时**：`ControlMiniportSend` / `ControlMiniportDetach` 等待时一律传 `NULL`，同步命令就是等到完成为止。给它配"万一不回话"的上限等于把内部的猜测固化成行为。

`SRB_IO_CONTROL.Timeout` 仍然填 3600 秒：生命周期 SRB 会挂起，这个字段真的生效，它是**端口驱动的兜底**，不是驱动的活性判断。公开文档没有定义取 0 的含义（只说明"请求可以执行的秒数"），不拿未定义语义去赌。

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

所以 `YdExecuteEject` 里等 `AdoptStagingAck` 的 3 秒属于"保证系统侧有确定结果"，不是兜底，**不再作为欠账追究**。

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
| `SRB_IO_CONTROL.Timeout = 3600` | 端口驱动兜底 | 见 §4.5 |

媒体 worker 等在系统页调度上（`MmProbeAndLockPages`）**不是欠账**：驱动依赖的就是系统的
页调度能力，页卡住属于网络/磁盘/系统故障，我们不在驱动里为它加超时或兜底。这与极简核心
的判据一致——数据库不会因为文件系统可能超时就去补各种重试和承诺。

## 6. 验证现状

最近一次完整验收是 2026-12-07（重写收口后）：

- SCSI / KMDF Release 0 警告 0 错误；装机 `0.1.2.248 / 0.1.2.240`。
- `normal-200`、`target-reuse-200`、`session-close-200` 各 200 轮，4 线程并发 200 次，
  建盘/删盘/关闭竞争套件全部 `errors=0`；关闭带盘会话 1.7 秒完成。
- 安全弹出（槽路径、页交付、网络盘）均完成 `StopPending → 应用 ack → 移除`；
  `FlushFileBuffers` 36 ms。
- 系统日志无 `disk` / `storport` 错误事件，无 bugcheck。

明细见 [2026-12-07 归档](../../progress/2026-12-07.md)。
