# 驱动生命周期保证与设计取舍（YumeDiskKMDF / YumeDiskSCSI）

本文只描述两个驱动自身承诺什么、每个等待由谁保证前进、以及为什么这样设计。
AppKernel 及以上需要什么不在本文范围内。

判据来自[开发原则 · 极简核心](../../development/development-principles.md)：

- 保证是单向的：上游向下游保证环境，下游不为上游的失败做防御；
- 下游可能出错，上游必须承受；
- 例外只覆盖跨不可控边界的通信（网络、远端介质），且不向内传染。

## 1. 驱动只承诺三件事

1. **受理即确定。** 命令进来，要么当场给出确定结果，要么明确拒绝；不存在"先收下、可能永远不完成"。
2. **受理即有界完成。** 一旦受理，驱动自己负责推进到成功、取消或硬件错误三者之一。
3. **拒绝只有两种理由**：参数非法，或资源被占（队列满 / 适配器正在停止）。被拒时命令没有产生任何副作用。

对应地，驱动内部**不做**：超时完成、内部重试、补发、延迟事件、去重标志。

## 2. 逐操作：谁推进、谁保证

| 操作 | 执行体 | 完成条件 | 拒绝条件 | 谁保证完成 |
| --- | --- | --- | --- | --- |
| 打开会话（`ControlEvtFileCreate`） | KMDF 同步 | miniport 打开 + 端点挂接成功 | 已有会话打开（`SHARING_VIOLATION`） | KMDF 自己；失败路径不持锁收尾 |
| 心跳 | KMDF 同步 | 状态检查通过并回包 | 会话未就绪 | KMDF 自己，不碰 SCSI |
| QueryKmdfInfo / QueryScsiInfo | KMDF 同步 | 读缓存字段 | — | KMDF 自己 |
| CreateDisk | SCSI 作业槽 worker | 映射 + 实例切换完成 | 队列满 / worker 已停 | SCSI worker |
| RemoveDisk | SCSI 作业槽 worker | target 去活 + 在途 I/O 结算完成 | 同上 | SCSI worker |
| RemoveAllDisks | SCSI 作业槽 worker | 全部 target 去活 + 批量结算完成 | 同上 | SCSI worker |
| 系统移除（PnP SRB） | 槽空闲时就地；槽忙时 BUSY | 在途 I/O 结算 + `TargetRemoved` 交付 | 槽忙 → `SRB_STATUS_BUSY` | 端口驱动重试（见 §4.4） |
| 系统移除（`HwUnitControl`） | SCSI 作业槽 worker | 同上 | 队列满 / worker 已停 | SCSI worker；调用方 PASSIVE 有界等待 |
| NotifyDataChanged | KMDF 同步 | 转发 miniport 成功 | target 不可见 | KMDF + SCSI 同步路径 |
| ReadBatch / WriteBatch | KMDF slot → SCSI 队列 → 宿主媒体 | 宿主完成拷贝并回 ack | target 不在 Ready | **宿主媒体**（跨不可控边界，见 §4.6） |
| EventSlot | SCSI → 宿主 | 宿主交付事件或取消 | target 不在 Ready | 宿主；关闭时由 RemoveAll 取消 |
| CancelSlot | SCSI 同步 | 从队列摘除或标记取消 | — | SCSI 自己 |
| AdoptStagingAck | SCSI 同步 | 唤醒等待中的弹出 SRB | 无等待者 / attempt 不匹配 | SCSI 自己 |
| 弹出（START STOP UNIT） | SCSI flush worker | 排空 + 接管 ack 或 3 秒 | — | SCSI 自己（发起方等应答方，见 §4.9） |
| 适配器停止 | `HwFreeAdapterResources` | worker 停 + 排队作业取消并完成 SRB | — | SCSI 自己 |

## 3. 等待清单：每个等待的上游是谁

| 等待 | 位置 | 等谁 | 谁保证前进 | 不成立时 |
| --- | --- | --- | --- | --- |
| 作业槽提交 | `DiskSubmitJob` | 无（纯入队） | 不适用 | — |
| 作业执行 | `DiskJobThread` | 自己 | worker 串行取队列 | — |
| `HwUnitControl` 等作业 | `DiskUnitControl` | 自己的 worker | 作业有界 | 硬挂（PASSIVE，可查） |
| 建盘映射 | `MmMapViewInSystemSpace` | 内核 | 映射必然返回 | 硬挂 |
| 拆盘等在途 I/O 完成 | `DiskCompleteTargetPending` | SCSI 队列 | 只做完成，不等待 | — |
| 关闭 owner 选举 | `ControlSessionClose` CAS | 无 | — | 后到者等 `CloseDoneEvent`（所有构建无界） |
| 关闭 in-flight / slot 排空 | `ControlSessionDrain*` | SCSI 结算 | RemoveAll 已完成结算 | 无界（no-return） |
| 打开失败收尾 | `ControlSessionAbandonOpen` | miniport detach | SCSI 同步完成 | 硬挂（已删除持锁） |
| 心跳线程 join | `AkSessionStopHeartbeat`（AppKernel） | 心跳线程 | KMDF 心跳处理同步返回 | 有界 |
| 读写 SRB | SCSI 队列 | 宿主媒体 | 宿主/远端 | 跨边界，允许无限（§4.6） |
| flush 排空 | `DiskWaitFlushDrained` | 宿主 ack | 写结算路径发 `FlushProgressEvent` | 30 秒到期按失败完成（§4.10） |
| DIRECT ACK 拷贝排空 | `DiskWaitDirectAckCopiesIdle` | 驱动自己的拷贝 | 拷贝结束时发 `DirectCopyResetEvent` | 硬挂（可控域，没有 deadline） |
| 媒体 worker 停止 | `DiskShutdownMediaWorker` | 媒体 worker | 缺页完成 | 硬挂（跨远端介质，§5） |

## 4. 设计取舍

### 4.1 删掉 per-target 栅栏，换成作业槽

**原来**：每个 target 一个 `LifecycleBusy`，CAS 抢、显式放。抢不到返回 `STATUS_DEVICE_BUSY`，把重试甩给上层；建盘把 `MmMapViewInSystemSpace` 圈在栅栏里，栅栏持有时间等于映射时间；系统移除拿不到栅栏就静默丢弃。

**现在**：每个 target 一个状态（`Empty / Creating / Ready / Removing`），生命周期操作是排进作业槽的**作业**，由单个 worker 串行执行。提交方等的是**自己作业的完成**，不是别人释放的锁。

**取舍**：多了一个 worker 线程和一个队列，换来"等待方与被等待方不再互相依赖"。栅栏的语义是"持有者自己保证尽快释放"，而持有者由调用方决定，没人能约束；作业槽把这个责任收回到驱动内部。

### 4.2 单 worker 串行，不按 target 分片

**取舍**：一个慢 create 会挡住别的 target 的 remove。接受这个代价，因为生命周期操作不是热路径，而串行让"谁在执行"和"谁在等"彻底分开，没有跨 target 的锁序问题。真出现"一个盘映射慢拖住另一个盘弹出"再按 target 分片。

### 4.3 排队，不返回 BUSY

槽忙时新作业排在后面，提交方等自己的完成事件。等待时间 = 前面作业时间之和，每个作业有界，所以总等待有界。

**取舍**：`DEVICE_BUSY` 从生命周期命令的协议面消失，调用方不需要重试、退避、判断"再试会不会好"。代价是队列深度需要一个上限（当前 64），满了返回 `INSUFFICIENT_RESOURCES`——这是确定的拒绝，不是"稍后再试"。

### 4.4 PnP 移除用 BUSY，不保住 SRB

**依据**（官方文档原文）：Storport Queue Management —— *"If a miniport driver completes a request with a busy status (SRB_STATUS_BUSY or SCSISTAT_BUSY), the port driver will retry the request an indefinite number of times, until the request fails or is completed."*

**取舍**：槽忙时返回 `SRB_STATUS_BUSY`，重试循环在端口驱动里，属于"上游承受下游失败"。另一条路（`HwStartIo` 返回 TRUE 保住 SRB、稍后再完成）没有文档依据：`HwStartIo` 原文只说明返回值含义，官方示例对 PnP remove 全部同步完成。按"不拿未定义语义去赌"，选 BUSY。

`HwUnitControl` 的移除分支是同步回调、无法让端口驱动重试，只能提交作业并在 PASSIVE 有界等待。

### 4.5 删掉控制命令的超时，保留 SRB Timeout

KMDF 发给 SCSI 的控制命令**没有超时**：`ControlSendMiniportBuffer` / `ControlDetachMiniportEndpoint` 等待时一律传 `NULL`，同步命令就是等到完成为止。给它配"万一不回话"的上限等于把内部的猜测固化成行为。

`SRB_IO_CONTROL.Timeout` 仍然填 3600 秒：生命周期 SRB 会挂起，这个字段真的生效，它是**端口驱动的兜底**，不是驱动的活性判断。公开文档没有定义取 0 的含义（只说明"请求可以执行的秒数"），不拿未定义语义去赌。

### 4.6 读写 SRB 允许无限

读写等的是宿主媒体，而宿主媒体可能是远端介质——这是"跨不可控边界"的例外。驱动不为它设上限；活性靠心跳，回收靠关闭会话。

这条同时说明：数据面不需要超时，控制面不需要超时，**两者都不该由驱动自己发明时间**。

### 4.7 debug 预算已删除

debug 阶段预算（cleanup/in-flight/slot/runtime stop/detach 各自的检测窗口）和配套的关闭故障快照、故障注入已经在 2026-12-06 一并删除。

理由是它们让 debug 的行为偏离 release 的等待语义：debug 超时后返回，owner 却还在使用同一个 file context，而框架此时已经可以删除对象——这是一条释放后使用路径。删掉之后，debug 与 release 在关闭路径上完全一致：等到结清，或者硬挂。

排查手段不再由驱动提供；需要现场时用调试器或转储。

### 4.8 打开失败路径不持锁

失败时这个 file context 从未进入 Active：SessionId 为 0、端点没挂、watchdog 没启动、独占打开还没有第二个持有者。此刻没有其他线程能访问它，加锁保护的是一个没有读者的临界区——而持锁等 miniport 应答会让之后所有需要这把锁的路径一起停住。

### 4.9 弹出接管确认的 3 秒是必要行为，不是兜底

弹出时 SCSI 要问宿主"还有没有要接管的数据"，等宿主回答。

判据是**等待方能不能强制让这个等待前进**：SCSI 没有任何办法让宿主开口——应用可能已经退出、事件线程已经停了、进程卡住了。它无法强制，就必须给自己一个确定结果，否则这次弹出没有终点。

所以 `DiskWaitStopAck` 的 3 秒属于"保证系统侧有确定结果"，不是兜底，**不再作为欠账追究**。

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
| SCSI 媒体 worker 停止 / rundown | 无界等待 | 跨远端介质边界 |
| `SRB_IO_CONTROL.Timeout = 3600` | 端口驱动兜底 | 见 §4.5 |

## 6. 验证现状（2026-12-06）

- KMDF / SCSI Debug + Release：0 警告 0 错误（`/W4 /WX`）。
- 200 轮建删、200 轮固定 target 复用、4 线程并发建删 200 次、建盘竞争 50 轮、并发删除 50 轮、会话关闭重开 50 轮、关闭与建删竞争 20 轮：全部 0 错误。
- 外部裸设备：只读打开、读写打开、`IOCTL_STORAGE_EJECT_MEDIA` 均成功，弹出后盘从 `Get-Disk` 消失。
- 系统日志无 `disk` / `storport` 事件，无 bugcheck。
