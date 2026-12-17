# AppKernel 模型

本文是 AppKernel 的唯一模型口径：公开面、对象与状态、三个数据面、事件语义、拆除、命令分类、资源模型和已知取舍。代码按本文重写；实现细节（函数签名、结构体字段）只在 SDK 文档里展开。

驱动侧冻结在 0.1.2.2，协议命令集不变。AppKernel 与驱动、宿主的关系只有三处：同步控制命令、异步数据槽、会话级事件通道。旧宿主（0.1.2.1）不兼容，不做能力位或兼容层。

## 1. 定位

AppKernel 是宿主与驱动之间的**会话/资源编排层**：

- 管会话、盘句柄、worker 线程、写事件 ack 跟踪和租约计数；
- 把驱动的槽/事件翻译成宿主回调；
- 不实现媒体、不实现文件系统、不解释宿主给的 `ClientToken`、不替宿主做重试策略。

它不承担驱动的职责：不做全局生命周期队列、不做“受理即资源齐备且执行不可失败”的银行家算法、不发明超时。

## 2. 公开面

### 2.1 句柄

| 句柄 | 获得 | 使用 | 失效 |
| --- | --- | --- | --- |
| 会话句柄（`UINT32`） | `AkOpen` | 建盘、删全部盘、关会话、查询 | `AkClose` 完成（sweep 只 retire 盘句柄，不 retire 会话） |
| 盘句柄（`UINT32`） | `AkCreateDisk` | 删盘、查询、事件回调内接管自身 staging | `AkRemoveDisk` 完成，或 `DeviceRemoved` 回调返回 |

句柄是纯 id + entry pin。retire 之后 lookup 返回 `NOT_FOUND`，不会解引用旧对象。并发 remove/close 由 entry 的拆除态和生命周期门线性化，重复 remove 返回 `DEVICE_BUSY` 或 `NOT_FOUND`，不二次拆除。

### 2.2 建盘参数

- 会话句柄；
- `ClientToken`：应用侧关联 token，只在 AppKernel 的应答和等待态里原样带回，不进入线协议；
- 容量、扇区大小、队列深度、读/写 worker 数、读切片、写槽大小、ack 批量上限；
- `PageDelivery` 开关 + `MediaSection`（section 句柄）；
- `AK_DISK_OPS`：读/写/事件回调、槽缓冲池、租约归还回调。

盘在驱动侧的标识不是 target，而是 `AkCreateDisk` 返回的 32 位不透明 `AK_DISK_HANDLE`：
建删盘、读写批、`CancelSlot`、事件和槽头都带它，驱动只把它当路由键。

**模式校验只看“所选模式有没有给齐东西”**：

| 模式 | 必须 | 忽略/可选 |
| --- | --- | --- |
| `PageDelivery=1` | `MediaSection != 0`、`on_event` | 槽路径的读写回调、槽缓冲回调可以全为空；`MediaSection=0` 拒绝 |
| `PageDelivery=0` | 槽路径读回调、`stage_write`、槽缓冲借还、`on_event` | `MediaSection` 给了也忽略；`read_source`/`write_target` 各自成对，给了必须配对 |

两种模式都要求 `on_event`，因为系统移除/弹出两种模式都会收到。

### 2.3 事件回调

`on_event` 同步调用，通常在会话事件线程上执行；建盘 `Starting` 窗口缓存的事件在 `AkCreateDisk` 线程上交付（§5）。返回：

- `Handled`：事件已处理；
- `NotHandled`：本次不处理；
- `Failed`：处理失败。

回调内宿主对 `StopRequest` 只做可逆准备（接管 staging 但不拆盘、不启动与正常写无序竞争的写回）；AppKernel 不持有 staging 字节。回调返回后 AppKernel 负责向驱动回 `StopResponse`，再用本地 `StopResult` 回传提交结果；宿主不再自己发应答。

### 2.4 新增/删除的公开面

- 建盘参数删除 `TargetId`，新增 `ClientToken`；盘级事件/状态和 `AK_RESPONSE` / `AK_DISK_WAIT_STATE` 统一按 32 位 `AK_DISK_HANDLE` 关联，应答和等待态原样带回 `ClientToken`。
- 新增 `write_event_finished(disk_ctx, event_id, status)`：每笔写事件终态恰好调用一次，触发点是驱动的 `Closed[]`（`{EventId, Status}`，写事件介质的唯一终态来源）。成功和失败终态都交，二者都等已发分片全部结算后交付，且只对宿主见过的写事件（驱动已发出过至少一个分片）交付。成功表示全部 seq 已 ack 且系统写请求成功、宿主提交 staging，失败/取消表示回滚/丢弃。仅槽路径使用；页路径没有写事件，不调用。移除/关闭不保证逐事件回调，记录直接释放，宿主靠 `DeviceRemoved` / close 清理 staging。
- 删除 staging 记账面：`AkDiskTakeStaging`、`AK_STAGING_TAKE`、`WriteFinalCommitted` / `WriteFinalRejected` 响应都不再存在；staging 字节只归宿主。
- 删除 `AK_OPEN_PARAMS.HeartbeatIntervalMs`：心跳间隔是 AppKernel 内部常量。
- 删除 `QueryScsiInfo` 与 `ScsiVersionBe`：SCSI 版本由子适配器启动时上报、每次 `CreateDisk` 校验，线协议命令号 2 保留为空洞。

## 3. 对象与状态

### 3.1 会话

`Init → Starting → Running → Closing → Closed`；`Broken` 是 Running 的终态旁支，只表示传输确定不可用，close 仍必须能收口。

唯一写者是 `session` 面：open/close、心跳、命令失败。`TransportReady`、`SessionId`、`ControlFile` 的读取一律走快照，不裸读。

### 3.2 盘

`Init → Starting → Running → Removing → Closed`；`Broken` 只能从 `Running` 进入，**不得覆盖 `Removing`/`Closed`**。

唯一写者是盘的生命周期面（create/remove/sweep 共用同一 teardown）。数据面 worker 只允许在 Running 时因自身命令失败置 `Broken`；已进入拆除的盘不再接受新的状态写入。

### 3.3 引用与 pin

- 会话 entry 有引用计数；`AkClose` 在独占门内 sweep 所有盘 entry，释放门后再 retire 会话 entry，门外等引用降到 1 再销毁。
- 盘 entry 持有一份会话引用；盘句柄 pin 覆盖一次 API 调用。
- 宿主 `disk_ctx` 的存活由“回调闸门 + 事件线程按 `DiskHandle` pin 盘”共同保证：`AkRemoveDisk` 返回或 `DeviceRemoved` 回调返回后，不会再有该盘的宿主回调进入。

## 4. 三个数据面

### 4.1 槽路径·读

1. 读 worker 投 `READ_BATCH`（携带上一批 ack）；
2. 驱动填事件；
3. 逐笔调 `read_bytes`（或 `read_source`）取得媒体字节；
4. 回程叠加 staging overlay：已 ack、未提交的写覆盖到读缓冲；
5. 组下一批 ack 投递。

读是同步取数；overlay 是回程动作，不改变“读回调返回即数据可用”的语义。

### 4.2 槽路径·写

1. 写 worker 投 `WRITE_BATCH`（小槽批 + 1 格大槽批）；批级成功只表示命令被受理，逐项结果看结果缓冲；
2. 逐槽选择路径：
   - `write_target` 给出媒体地址：直写，槽缓冲留在批里，微端口在结算 ack 时拷入；
   - 否则 `stage_write`：槽缓冲所有权交给 staging，记录先进 staging；
3. 立即向驱动回 ack；
4. 先按 `FilledCount` 逐槽 stage，再应用 `Closed[]`：驱动按自己记账给出写事件终态，成功和失败都交、失败立即交。同一结果里可能同时出现剩余槽和该事件的失败 close，先 stage 后应用才不会把刚重建的记录再回滚掉；
5. `Closed[].Status` 是 staging 的唯一终态：`Status == 0` 时交给**宿主提交线程**写进媒体（AppKernel 不持有媒体，也没有 commit 线程），负值由宿主回滚/丢弃整笔 staging。`write_event_finished` 恰好调用一次；
6. 逐项 `AckStatus` 的 2 bit 码只用于发现协议违规：`2`（无效）记协议失败，`0`（已结算）和 `1`（事件已不在）都不收口 staging。

`stage_write` 的 ack 发生在写进媒体之前；“写成功”表示“记录已进 staging”，不表示已落盘。`write_event_finished` 成功表示“该事件所有已发分片都成功 ack 且系统写请求成功”，也不表示媒体已落盘。失败 close 可能与同事件的剩余槽出现在同一个结果里，所以宿主在同一结果内先 stage 槽、后应用 closed；`closed` 的处理一定排在所有已发分片的 `stage_write` 之后。

### 4.3 页交付

`PageDelivery=1` 且 `MediaSection` 有效：

- KMDF 在应用线程上下文把 section 句柄换成 section 对象；
- SCSI 映射 pageable 视图，每笔请求建 MDL/锁页读写（单元 page worker）；
- AppKernel **不启动读/写 worker、不投批、不产生数据面回调**；
- 应用只保留控制面：建删、事件、心跳、查询。

页交付盘的读写完全由驱动完成，AppKernel 不参与数据搬运。

### 4.4 槽路径行为基线（重写不改行为）

重写只改 AppKernel 的内部结构与公开面/事件/生命周期模型；**槽路径对驱动的那一侧保持现有行为**，以 0.1.2.2 之前的实现和现有验收数据为基线：

- `READ_BATCH` / `WRITE_BATCH` 的批次形状与投递节奏不变：读批携带上一批 ack（捎带 ack），写批同样捎带；
- 读批与写批的槽数自适应规则不变；两侧的收缩步长和回升目标不同，现行规则见 [AppKernel 数据面 worker 与批次推进](../../protocols/driver-app/architecture.md#appkernel-数据面-worker-与批次推进)；
- 空闲处理：无读/写时由驱动冲刷未满批，worker 见到空批仍立即重投；读空批完成本身不放大等待窗口，写空批完成会把等待窗口按 10→100 ms 退避；
- 读批的**输出长度按本次活跃槽数收缩**（事件区基址仍按最大槽数固定），缓冲区本身按最大槽数分配：Q1 下每笔 4K 读不需要让驱动处理最大槽数的 result 区；
- 写批的**输出长度同样按本次投递的活跃槽数收缩**，缓冲区按最大槽数分配；驱动按请求里的 `SlotCount` 校验输出长度，批形状与投递节奏不变；
- 写批形状不变：每个写 worker 一副小槽批（多槽）+ 一副大槽批（1 槽），驱动按“装得下这一片的最小槽”选择；
- direct/stage 选择不变：能拿到 `write_target` 就直写并由微端口在 ack 结算时拷入，否则 `stage_write` 进 staging；
- 冲刷、取消（`CancelSlot`）、停止时的批收口顺序不变；写批退休一律以 `STATUS_SUCCESS` 完成，逐项结果由结果缓冲交代，见 [`command-set.md`](../../protocols/driver-app/command-set.md)；
- 唯一允许的行为差异是本文 §10 列出的模型取舍（同步事件回调、弹出窗口读旧值、事件路由、心跳内部化），槽路径的时序、批量、AIMD、捎带 ack 不在其中。

重写后的验收以现有 `normal-200`、`devid-reuse-200`、`session-close-200`、并发建删、create/remove race、close/remove race、`system-eject-200` 和页交付 16 项矩阵为基线；槽路径的吞吐/延迟不应低于重写前。

## 5. 事件面

会话级事件通道：每会话一条挂起提交，记录带 `DiskHandle`、kind、attempt、status。会话事件线程按 `DiskHandle` 找盘、调 `on_event`，然后重投；`StopResult` 由 AK 在提交 `StopResponse` 后本地生成，不走驱动通道。建盘 `Starting` 窗口内到达的事件先按盘缓存，`DiskOnline` 之后按 StopRequest、DeviceRemoved 的顺序交付；建盘失败时缓存丢弃。

| 事件 | 语义 | 回调内 | 回调返回后 | 句柄 |
| --- | --- | --- | --- | --- |
| `StopRequest` | 系统安全弹出已排空，请宿主做可逆准备 | 只做可逆准备，保持介质可服务 | AppKernel 回 `StopResponse`；弹出等待继续 | **仍有效**，直到 `StopResult`、`DeviceRemoved` 或宿主显式 `AkRemoveDisk` |
| `StopResult` | AK 本地配对结果，沿用同一 attempt | 按结果结算准备：成功提交清理，非零回滚 | 同意且 `Status==0` 表示 SCSI 已提交移除；失败保持挂载 | 仍有效 |
| `DeviceRemoved` | 系统移除了 unit，单向通知 | **最后一次使用句柄**：取走 staging、释放宿主资源 | AppKernel 完成 retire 与 `DiskRemoved` 应答（回调前已停数据面） | 回调返回即失效 |

规则：

1. 回调同步；除建盘 `Starting` 窗口外，AppKernel 不排队、不延后、不替宿主保存事件。`Starting` 窗口内到达的盘级事件缓存到 `DiskOnline` 之后，由 `AkCreateDisk` 线程按驱动发布顺序交付。
2. `StopRequest` 返回 `Handled` → 提交成功 `StopResponse`；`NotHandled`/`Failed` → 提交失败应答，盘保留、句柄保留（驱动让弹出失败、设备保留）。每次已交付的 `StopRequest` 都配对一次 `StopResult`；拒绝或准备失败时零结果只表示驱动已收到答复，非零表示需要回滚。
3. `DeviceRemoved` 没有 ack；回调返回后完成 retire，不要求宿主再调 `AkRemoveDisk`。
4. 不做“等回调”的超时；3 秒 `StopResponse` 预算内没返回是宿主的问题。

已知代价：会话事件线程单线程，慢接管会串行化其他盘的事件。这是同步事件模型的固有取舍。

## 6. 拆除

唯一路径：停新 I/O → 停 worker → 关宿主回调闸门 → 等已进入的回调（含 must-run 归还） → 释放资源 → retire entry → 发 `DiskRemoved`。

- 先发停止信号、后 join：`REMOVE_DISK` 要先把 worker 已提交的批走完，target 才会被拆分；先 join 会和驱动拆除互等。
- 回调闸门关闭后，归还类回调（槽缓冲、租约）仍执行，保证宿主计数回到零。
- 没有“拆除失败保留对象”的分支；worker 停不下来就不返回。
- 单盘路径的句柄失效点只有两个：`AkRemoveDisk`/`AkRemoveAllDisks` 完成，或 `DeviceRemoved` 回调返回；`AkClose` 的 sweep 也会让会话内所有盘句柄失效。

关会话：置 `Closing` → 先置停止位并停心跳 → 发送 `CloseSession`（命令 8，一次完成会话关闭与全部盘拆除）→ join 事件线程 → sweep 盘 → 释放独占门 → retire 会话、置 `Closed` → 等 pin 排空 → 销毁。先置停止位是为了避免事件线程在关闭后重投产生假 Broken。

## 7. 命令与重试

| 类别 | 状态 | 处理 |
| --- | --- | --- |
| 确定成功 | `SUCCESS` / `NOT_FOUND`（删盘语义） | 收口 |
| 可重试 | `DEVICE_BUSY`、`DELETE_PENDING`、`TIMEOUT`、`CANCELLED` | 仅当传输仍可用时退避重试；`CreateDisk` 的 `DELETE_PENDING` 例外，直接返回宿主 |
| 终态 | `DELETE_PENDING` 出现在 close/remove 且传输已不可用 | 当“驱动正在关闭”收口，不再无限重试 |
| 参数错误 | `INVALID_PARAMETER`、`SHARING_VIOLATION` | 确定失败，不重试 |

- 响应状态以驱动写回的 `Header.Status` 为准，不只看 Win32 映射；补齐 `ERROR_ALREADY_EXISTS` 等映射。
- 槽池满（`DEVICE_BUSY`）在数据面是**可重试**，不是 Broken。

## 8. 资源模型

驱动的“受理即资源齐备、执行不可失败、全局串行”不适用于 AppKernel：槽池在 KMDF、缓冲池和媒体在宿主，都是租用资源，执行中途会失败。AppKernel 用三类资源规则：

| 类 | 内容 | 规则 |
| --- | --- | --- |
| **O 自有** | 会话/盘对象、entry、线程、写事件跟踪记录（按 EventId，只存终态与失败计数，不含载荷）、队列 | 建盘前分配；失败返回 `INSUFFICIENT_RESOURCES`；不发布半成品；staging 字节不在 AppKernel |
| **L 租用** | KMDF 槽、宿主槽缓冲、读源租约、直写租约、媒体实例 | 每步都有回落：BUSY 可重试、缓冲拿不到回失败 ack、`read_source` 失败退回 `read_bytes`、`write_target` 失败退回 `stage_write`；失败不得留下半状态 |
| **F 背压** | staging backlog、批深度、槽深度 | 只等自己能推进的（宿主提交线程排空）；外部媒体写不设超时 |

### 8.1 盘标识

- AppKernel 在 `AkCreateDisk` 时从句柄表分配 32 位不透明 `AK_DISK_HANDLE`；类型位 + 代际 + 槽索引编码，驱动只把它当路由键。
- 宿主用 `ClientToken` 把异步应答和等待态关联回自己的盘；`ClientToken` 不进线协议。
- 没有 target 空间、没有自动选择、没有游标或冷却期；`CREATE_DISK` 不带 target。
- `CREATE_DISK` 成功响应到达时 SCSI 单元已经 `Ready`：KMDF 在 `PrepareReady` 完成后才完成建盘。
  建盘事务进行中（盘行 `Starting` / `Configuring`）同一 `DiskHandle` 的删盘由驱动返回
  `DEVICE_BUSY`。
- 句柄表满、驱动拒绝或资源不足时建盘失败，错误原样返回；迟到事件找不到存活盘就丢弃。

### 8.2 资源上限

- 每盘槽预算 = `QueueDepth / worker` 的分配；AppKernel 只算自己的槽数，不假设 KMDF 槽池无限。
- 宿主缓冲池计数、读/写租约计数必须成对归还；这是宿主与 AppKernel 的契约，不是银行家算法。

## 9. 心跳

- 心跳是 AppKernel 内部线程，固定间隔（实现取 1 秒），不对外暴露参数。
- 心跳失败 → 会话 `Broken`（传输确定不可用）。
- AppKernel 不做看门狗；唯一 watchdog 是 KMDF 的心跳超时（10 秒），它关会话，AppKernel 后续命令得到关闭态。

## 10. 已知语义取舍

1. **准备窗口内的读**：宿主在 `StopRequest` 回调里把 staging 记录和介质实例取到准备上下文后，新读需要等 `StopResult` 结算；成功提交后由 `DeviceRemoved` 收尾，失败则把记录按正常写路径写回并恢复挂载。模型只保证“写不丢”，不保证准备窗口内并发读的 read-your-writes。
2. **慢准备串行化**：会话事件线程单线程，一个盘的慢准备/结果回调会延迟其他盘的事件；`StopResponse` 的 3 秒预算是 KMDF 的耐心，宿主应尽快返回可逆准备结果。
3. **迟到的盘事件直接丢弃**：事件按 `DiskHandle` 路由，找不到存活盘就不回调宿主；AppKernel 不重试、不冷却、不改其他盘状态。建盘失败时 `Starting` 窗口缓存的记录同样丢弃，不交付给失败的建盘调用。
4. **无超时**：所有等宿主回调的路径都没有超时；卡住是宿主的问题。

## 11. 审计 17 条在新模型中的落点

| 审计 | 模型规则 |
| --- | --- |
| #1 槽池 BUSY | 数据面 `DEVICE_BUSY` 可重试，不置 Broken |
| #2 close/remove 的 DELETE_PENDING | 命令分类：传输不可用时为终态 |
| #3 `write_target` 空输出 / `read_source` 租约 | 成功但输出不可用时按 `NOT_SUPPORTED` 回落拷贝/暂存；租约必须成对归还 |
| #4 空闲 IDLE 空转 | 读面：空批完成立即重投；退避只发生在等待冲刷窗口 |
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
- **D 事件与外部异步**：会话通道、两类事件、DiskHandle、回调分发；
- **E 写提交与失败出口**：staging、提交线程、final 三态、reset/close 的失败回传。

宿主回调契约单列一节（见 §2.3、§6）：谁可阻塞、谁是 must-run、`on_event` 不在 worker join 集合里、notify / take-staging 不取会话生命周期门。

不变式：

- I1 句柄 retire 后 lookup 一律 `NOT_FOUND`；
- I2 盘的 `Broken` 不覆盖 `Removing`/`Closed`；
- I3 拆除返回后不再有该盘的宿主回调；
- I4 租用资源（槽、缓冲、读源、直写）成对归还；
- I5 `StopRequest` 的 `StopResponse` 只表示可逆准备的决定，不表示弹出成功；`StopResult` 的 `Status` 才表示提交结果，同意且零才提交移除；
- I6 `DeviceRemoved` 回调是句柄的最后一次使用；
- I7 心跳只由 AppKernel 发，唯一 watchdog 在 KMDF；
- I8 盘句柄由 AppKernel 句柄表分配，宿主用 `ClientToken` 关联自己的盘；没有 target 选择；
- I9 等宿主回调无超时。

## 13. 验收

- 单元：`AppKernelWriteEventTest`（写事件终态、失败后分片结算）与 `AppKernelTuningTest`（批槽收缩/回升、退避），由 `ctest` 运行；句柄 pin/retire、状态机非法转移、命令分类、overlay 顺序、租约/缓冲配对仍待补单元测试。
- 集成：`AppKernelLifecycleTest` 在装好 KMDF 与 SCSI 驱动的 VM 上手工运行，覆盖建盘参数校验失败、连续建盘、删除与 `RemoveAllDisks`、句柄复用和 response 顺序。
- VM：`normal-200`、`devid-reuse-200`、`session-close-200`、并发建删、create/remove race、close/remove race、`system-eject-200`。
- 边界：`QueueDepth=1`；`StopRequest` 返回 `NotHandled`/`Failed` 时保留盘与句柄；多 fragment 写在失败、取消、迟到 fragment 下只调用一次 `write_event_finished`；非法写槽头的失败路径；页交付 16 项矩阵。
- 手工：多盘弹出、关闭时弹出、卸载时弹出、看门狗、页交付 16 项矩阵。
- 事件专项：慢接管、`StopRequest` 失败保留盘、`DeviceRemoved` 回调返回后完成 retire、弹出窗口读旧值（§10.1）。
