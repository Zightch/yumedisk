# AppKernel 模型

本文是 AppKernel 的唯一模型口径：公开面、对象与状态、三个数据面、事件语义、拆除、命令分类、资源模型和已知取舍。代码按本文重写；实现细节（函数签名、结构体字段）只在 SDK 文档里展开。

驱动侧冻结在 0.1.2.2，协议命令集不变。AppKernel 与驱动、宿主的关系只有三处：同步控制命令、异步数据槽、会话级事件通道。旧宿主（0.1.2.1）不兼容，不做能力位或兼容层。

## 1. 定位

AppKernel 是宿主与驱动之间的**会话/资源编排层**：

- 管会话、盘句柄、worker 线程、staging 记录和租约；
- 把驱动的槽/事件翻译成宿主回调；
- 不实现媒体、不实现文件系统、不决定 target 选择策略、不替宿主做重试策略。

它不承担驱动的职责：不做全局生命周期队列、不做“受理即资源齐备且执行不可失败”的银行家算法、不发明超时。

## 2. 公开面

### 2.1 句柄

| 句柄 | 获得 | 使用 | 失效 |
| --- | --- | --- | --- |
| 会话句柄（`UINT32`） | `AkOpen` | 建盘、删全部盘、关会话、查询 | `AkClose` 完成或被会话 sweep 收回 |
| 盘句柄（`UINT32`） | `AkCreateDisk` | 删盘、查询、事件回调内取 staging | `AkRemoveDisk` 完成，或 `TargetRemoved` 回调返回 |

句柄是纯 id + entry pin。retire 之后 lookup 返回 `NOT_FOUND`，不会解引用旧对象。并发 remove/close 由 entry 的拆除态和生命周期门线性化，重复 remove 返回 `DEVICE_BUSY` 或 `NOT_FOUND`，不二次拆除。

### 2.2 建盘参数

- 会话句柄；
- `TargetId`：`0..254` 显式指定；`255` 表示由 AppKernel 选**最低的空闲 target**；
- 容量、扇区大小、队列深度、读/写 worker 数、读切片、写槽大小、ack 批量上限；
- `PageDelivery` 开关 + `MediaSection`（section 句柄）；
- `AK_DISK_OPS`：读/写/事件回调、槽缓冲池、租约归还回调。

**模式校验只看“所选模式有没有给齐东西”**：

| 模式 | 必须 | 忽略/可选 |
| --- | --- | --- |
| `PageDelivery=1` | `MediaSection != 0`、`on_event` | 槽路径的读写回调、槽缓冲回调可以全为空；`MediaSection=0` 拒绝 |
| `PageDelivery=0` | 槽路径读回调、`stage_write`、槽缓冲借还、`on_event` | `MediaSection` 给了也忽略；`read_source`/`write_target` 各自成对，给了必须配对 |

两种模式都要求 `on_event`，因为系统移除/弹出两种模式都会收到。

### 2.3 事件回调

`on_event` 同步调用，在会话事件线程上执行，返回：

- `Handled`：事件已处理；
- `NotHandled`：本次不处理；
- `Failed`：处理失败。

回调内宿主可以用盘句柄调用 `AkDiskTakeStaging`，把 staging 记录和租约取走。回调返回后 AppKernel 负责向驱动回 `AdoptStagingAck`（仅 `StopPending`）；宿主不再自己发 ack。

### 2.4 新增/删除的公开面

- 新增 `AkDiskTakeStaging(disk, &out)`：返回 `{ taken, remaining, attempt }`，只读/清 AppKernel 侧的 staged fragment 计数与当前 attempt，不发控制命令；真正的 staging 记录在宿主自己的 staging 里，由宿主的 settle 取走。
- 删除 `AkDiskReportStagingAdopted`：ack 由 AppKernel 在事件回调返回后统一发。
- 删除 `AK_OPEN_PARAMS.HeartbeatIntervalMs`：心跳间隔是 AppKernel 内部常量。

## 3. 对象与状态

### 3.1 会话

`Init → Running → Closing → Closed`；`Broken` 是 Running 的终态旁支，只表示传输确定不可用，close 仍必须能收口。

唯一写者是 `session` 面：open/close、心跳、命令失败。`TransportReady`、`SessionId`、`ControlFile` 的读取一律走快照，不裸读。

### 3.2 盘

`Init → Starting → Running → Removing → Closed`；`Broken` 只能从 `Running` 进入，**不得覆盖 `Removing`/`Closed`**。

唯一写者是盘的生命周期面（create/remove/sweep 共用同一 teardown）。数据面 worker 只允许在 Running 时因自身命令失败置 `Broken`；已进入拆除的盘不再接受新的状态写入。

### 3.3 引用与 pin

- 会话 entry 有引用计数；`AkClose` 在独占门内 retire 会话 entry，门外等引用降到 1 再销毁。
- 盘 entry 持有一份会话引用；盘句柄 pin 覆盖一次 API 调用。
- 宿主 `disk_ctx` 的存活由“回调闸门 + 事件线程按 TargetId pin 盘”共同保证：`AkRemoveDisk` 返回或 `TargetRemoved` 回调返回后，不会再有该盘的宿主回调进入。

## 4. 三个数据面

### 4.1 槽路径·读

1. 读 worker 投 `READ_BATCH`（携带上一批 ack）；
2. 驱动填事件；
3. 逐笔调 `read_bytes`（或 `read_source`）取得媒体字节；
4. 回程叠加 staging overlay：已 ack、未提交的写覆盖到读缓冲；
5. 组下一批 ack 投递。

读是同步取数；overlay 是回程动作，不改变“读回调返回即数据可用”的语义。

### 4.2 槽路径·写

1. 写 worker 投 `WRITE_BATCH`（小槽批 + 1 格大槽批）；
2. 逐槽选择路径：
   - `write_target` 给出媒体地址：直写，槽缓冲留在批里，微端口在结算 ack 时拷入；
   - 否则 `stage_write`：槽缓冲所有权交给 staging，记录先进 staging；
3. 立即向驱动回 ack；
4. **宿主提交线程**把 staging 记录写进媒体（AppKernel 不持有媒体，也没有 commit 线程）；
5. AppKernel 按 seq 位图收齐 ack 后发 `WriteFinalCommitted` / `WriteFinalRejected`；宿主收到 `Committed` 后再安排写回媒体。

`stage_write` 的 ack 发生在写进媒体之前；“写成功”表示“记录已进 staging”，不表示已落盘。`WriteFinalCommitted` 表示“这个写请求的所有 seq 都已被接收/ack”，也不表示媒体已落盘。

### 4.3 页交付

`PageDelivery=1` 且 `MediaSection` 有效：

- KMDF 在应用线程上下文把 section 句柄换成 section 对象；
- SCSI 映射视图、起媒体 worker，按 SRB 直接锁页读写；
- AppKernel **不启动读/写 worker、不投批、不产生数据面回调**；
- 应用只保留控制面：建删、事件、心跳、查询。

页交付盘的读写完全由驱动完成，AppKernel 不参与数据搬运。

### 4.4 槽路径行为基线（重写不改行为）

重写只改 AppKernel 的内部结构与公开面/事件/生命周期模型；**槽路径对驱动的那一侧保持现有行为**，以 0.1.2.2 之前的实现和现有验收数据为基线：

- `READ_BATCH` / `WRITE_BATCH` 的批次形状与投递节奏不变：读批携带上一批 ack（捎带 ack），写批同样捎带；
- 读批 AIMD 不变：初始 `min(YUMEDISK_READ_BATCH_MAX_SLOTS, ceil(QueueDepth / ReadWorkerCount))`，连续 3 次未满收缩，驱动回报积压够一整批才回升，10 ms 冷却；写批同源规则；
- 空闲处理：无读/写时由驱动冲刷未满批，worker 见到空批按 IDLE 处理并**立即重投**；退避只发生在等待未满批超时（冲刷）的窗口上（10→100 ms），空批完成本身不放大等待窗口；
- 读批的**输出长度按本次活跃槽数收缩**（事件区基址仍按最大槽数固定），缓冲区本身按最大槽数分配：Q1 下每笔 4K 读不需要让驱动处理最大槽数的 result 区；
- 写批的**输出长度同样按本次投递的活跃槽数收缩**，缓冲区按最大槽数分配；驱动按请求里的 `SlotCount` 校验输出长度，批形状与投递节奏不变；
- 写批形状不变：每个写 worker 一副小槽批（多槽）+ 一副大槽批（1 槽），驱动按“装得下这一片的最小槽”选择；
- direct/stage 选择不变：能拿到 `write_target` 就直写并由微端口在 ack 结算时拷入，否则 `stage_write` 进 staging；
- 冲刷、取消（`CancelSlot`）、停止时的批收口顺序不变；
- 唯一允许的行为差异是本文 §10 列出的模型取舍（同步事件回调、弹出窗口读旧值、target 选择、心跳内部化），槽路径的时序、批量、AIMD、捎带 ack 不在其中。

重写后的验收以现有 `normal-200`、`target-reuse-200`、`session-close-200`、并发建删、create/remove race、close/remove race、`system-eject-200` 和页交付 16 项矩阵为基线；槽路径的吞吐/延迟不应低于重写前。

## 5. 事件面

会话级事件通道：每会话一条挂起提交，记录带 `TargetId`、kind、attempt、status。会话事件线程按 `TargetId` 找盘、调 `on_event`，然后重投。

| 事件 | 语义 | 回调内 | 回调返回后 | 句柄 |
| --- | --- | --- | --- | --- |
| `StopPending` | 系统安全弹出已排空，等 staging 接管 | 取走 staging/租约 | AppKernel 回 `AdoptStagingAck`；弹出等待继续 | **仍有效**，直到 `TargetRemoved` 或宿主显式 `AkRemoveDisk` |
| `TargetRemoved` | 系统移除了 unit，单向通知 | **最后一次使用句柄**：取走 staging、释放宿主资源 | AppKernel 直接走拆除 | 回调返回即失效 |

规则：

1. 回调同步；AppKernel 不排队、不延后、不替宿主保存事件。
2. `Handled` → 成功 ack；`NotHandled`/`Failed` → 失败 ack，盘保留、句柄保留（驱动让弹出失败、设备保留）。
3. `TargetRemoved` 没有 ack；回调返回即拆除，不要求宿主再调 `AkRemoveDisk`。
4. 不做“等回调”的超时；3 秒 ack 预算内没返回是宿主的问题。

已知代价：会话事件线程单线程，慢接管会串行化其他盘的事件。这是同步事件模型的固有取舍。

## 6. 拆除

唯一路径：停新 I/O → 停 worker → 关宿主回调闸门 → 等已进入的回调（含 must-run 归还） → 释放资源 → retire entry → 发 `DiskRemoved`。

- 先发停止信号、后 join：`REMOVE_DISK` 要先把 worker 已提交的批走完，target 才会被拆分；先 join 会和驱动拆除互等。
- 回调闸门关闭后，归还类回调（槽缓冲、租约）仍执行，保证宿主计数回到零。
- 没有“拆除失败保留对象”的分支；worker 停不下来就不返回。
- 句柄失效点只有两个：`AkRemoveDisk`/`AkRemoveAllDisks` 完成，或 `TargetRemoved` 回调返回。

关会话：停心跳 → 先置停止位 → `REMOVE_ALL | CLOSE` → join 事件线程 → `Closed` → sweep 盘 → retire 会话 → 等 pin 排空 → 销毁。先置停止位是为了避免事件线程在关闭后重投产生假 Broken。

## 7. 命令与重试

| 类别 | 状态 | 处理 |
| --- | --- | --- |
| 确定成功 | `SUCCESS` / `NOT_FOUND`（删盘语义） | 收口 |
| 可重试 | `DEVICE_BUSY`、`DELETE_PENDING`、`TIMEOUT`、`CANCELLED` | 仅当传输仍可用时退避重试 |
| 终态 | `DELETE_PENDING` 出现在 close/remove 且传输已不可用 | 当“驱动正在关闭”收口，不再无限重试 |
| 参数错误 | `INVALID_PARAMETER`、`SHARING_VIOLATION` | 确定失败，不重试 |

- 响应状态以驱动写回的 `Header.Status` 为准，不只看 Win32 映射；补齐 `ERROR_ALREADY_EXISTS` 等映射。
- 槽池满（`DEVICE_BUSY`）在数据面是**可重试**，不是 Broken。

## 8. 资源模型

驱动的“受理即资源齐备、执行不可失败、全局串行”不适用于 AppKernel：槽池在 KMDF、缓冲池和媒体在宿主，都是租用资源，执行中途会失败。AppKernel 用三类资源规则：

| 类 | 内容 | 规则 |
| --- | --- | --- |
| **O 自有** | 会话/盘对象、entry、线程、staging 记录、队列 | 建盘前分配；失败返回 `INSUFFICIENT_RESOURCES`；不发布半成品 |
| **L 租用** | KMDF 槽、宿主槽缓冲、读源租约、直写租约、媒体实例 | 每步都有回落：BUSY 可重试、缓冲拿不到回失败 ack、`read_source` 失败退回 `read_bytes`、`target_ptr` 失败退回 `stage_write`；失败不得留下半状态 |
| **F 背压** | staging backlog、批深度、槽深度 | 只等自己能推进的（宿主提交线程排空）；外部媒体写不设超时 |

### 8.1 target 选择

- 显式 `0..254`：AppKernel 只校验范围，不判断是否“适合”。
- `255`：在会话锁内扫 `0..254`，取**最低的空闲 target**（当前没有注册盘）。
- 不做游标、不做冷却期、不因 `DELETE_PENDING` 自动换 target；驱动返回 `DELETE_PENDING` 原样给宿主。
- 迟到 unit 移除的风险由宿主承担：AppKernel 的自动选择只是便利，不保证避开刚被系统移除的 target。

### 8.2 资源上限

- 每盘槽预算 = `QueueDepth / worker` 的分配；AppKernel 只算自己的槽数，不假设 KMDF 槽池无限。
- 宿主缓冲池计数、读/写租约计数必须成对归还；这是宿主与 AppKernel 的契约，不是银行家算法。

## 9. 心跳

- 心跳是 AppKernel 内部线程，固定间隔（实现取 1 秒），不对外暴露参数。
- 心跳失败 → 会话 `Broken`（传输确定不可用）。
- AppKernel 不做看门狗；唯一 watchdog 是 KMDF 的心跳超时（10 秒），它关会话，AppKernel 后续命令得到关闭态。

## 10. 已知语义取舍

1. **弹出窗口内的读可以读到旧值**：`TakeStaging` 把记录移交给宿主媒体后，并发读如果已经取走媒体字节、尚未叠加 overlay，可能看不到这些已 ack 的写。模型只保证“写不丢”，不保证安全弹出窗口内并发读的 read-your-writes。
2. **慢接管串行化**：会话事件线程单线程，一个盘的慢接管会延迟其他盘的事件；3 秒 ack 预算内必须返回。
3. **target 迟到移除归宿主**：AppKernel 不隐藏、不重试、不冷却。
4. **无超时**：所有等宿主回调的路径都没有超时；卡住是宿主的问题。

## 11. 审计 17 条在新模型中的落点

| 审计 | 模型规则 |
| --- | --- |
| #1 槽池 BUSY | 数据面 `DEVICE_BUSY` 可重试，不置 Broken |
| #2 close/remove 的 DELETE_PENDING | 命令分类：传输不可用时为终态 |
| #3 `write_target` 空输出 / `read_source` 租约 | 成功必须给出有效输出；租约必须成对归还 |
| #4 空闲 IDLE 空转 | 读面：IDLE 完成进入等待，不立即重投 |
| #5 失败后 teardown | 拆除唯一路径，失败不跳过 teardown |
| #6 Broken 覆盖拆除态 | 状态机：Broken 只能从 Running 进入 |
| #7 心跳线程发布顺序 | 会话：先发布状态，再起线程 |
| #8 心跳间隔无上限 | 心跳参数从公开面删除 |
| #9 读批上限 8 | 资源：容量与活跃值分离 |
| #10 参数/成对校验 | 建盘前统一校验 |
| #11 响应头状态 | 命令：以 `Header.Status` 为准 |
| #12 文档/死代码 | 随重写删除 |
| #13 reset sweep 失败出口 | 写 final 的失败回传（单独方案） |
| #14–#16 驱动 | 0.1.2.2 已关闭 |
| #17 文档 | 本文与 SDK 文档同步 |

## 12. 耦合面与不变式

五个极大面：

- **A 对象生命周期与拆除**：句柄、entry、pin、worker/事件线程、闸门、close 时序；
- **B 数据面所有权与流控**：读/写槽、ack、租约、direct/stage、AIMD/冲刷、槽预算；
- **C 控制面命令与状态**：传输快照、命令分类、响应头、队列与 Broken；
- **D 事件与外部异步**：会话通道、两类事件、TargetId、回调分发；
- **E 写提交与失败出口**：staging、提交线程、final 三态、reset/close 的失败回传。

宿主回调契约单列一节（见 §2.3、§6）：谁可阻塞、谁是 must-run、`on_event` 不在 worker join 集合里、notify/report 不取会话生命周期门。

不变式：

- I1 句柄 retire 后 lookup 一律 `NOT_FOUND`；
- I2 盘的 `Broken` 不覆盖 `Removing`/`Closed`；
- I3 拆除返回后不再有该盘的宿主回调；
- I4 租用资源（槽、缓冲、读源、直写）成对归还；
- I5 `StopPending` 的 ack 只表示接管，不表示弹出成功；
- I6 `TargetRemoved` 回调是句柄的最后一次使用；
- I7 心跳只由 AppKernel 发，唯一 watchdog 在 KMDF；
- I8 target 选择策略归宿主，`255` 只做最低空闲；
- I9 等宿主回调无超时。

## 13. 验收

- 单元：句柄 pin/retire、状态机非法转移、命令分类、overlay 顺序、租约/缓冲配对。
- VM：`normal-200`、`target-reuse-200`、`session-close-200`、并发建删、create/remove race、close/remove race、`system-eject-200`。
- 边界：`QueueDepth=1`；`StopPending` 返回 `NotHandled`/`Failed` 时保留盘与句柄；宿主跳过 `AkDiskTakeStaging` 时的 fallback ack 计数；check/track 失败时补 `WriteFinalRejected`；页交付 16 项矩阵。
- 手工：多盘弹出、关闭时弹出、卸载时弹出、看门狗、页交付 16 项矩阵。
- 事件专项：慢接管、`StopPending` 失败保留盘、`TargetRemoved` 回调返回即拆除、弹出窗口读旧值（§10.1）。
