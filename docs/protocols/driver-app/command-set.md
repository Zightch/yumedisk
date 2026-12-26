# 命令与结构

## 定位

本文档定义驱动 / App 协议中的命令分类、固定结构体和当前数据面命令集。

## 命令分类

协议分为两层：

- `AppKernel / 业务宿主 <-> YumeDiskKMDF` 用户态控制协议
- `YumeDiskKMDF <-> YumeDiskSCSI` 私有 miniport 协议

用户态协议可以与 miniport 私有协议保持同构，但应保留清楚的结构划分。

## 消息头

所有命令共用一个固定 48 字节头：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| `0` | 4 | `Size` | 整条消息字节数（头 + payload） |
| `4` | 4 | `Command` | 命令号 |
| `8` | 4 | `Status` | 命令状态 |
| `12` | 4 | `Reserved0` | 保留 |
| `16` | 8 | `SessionId` | 控制会话标识 |
| `24` | 8 | `TxId` | 请求事务标识；建批时写入批 id，`CANCEL_SLOT` 在载荷 `SlotId` 里带回这个值，自己的头 `TxId` 不参与 |
| `32` | 4 | `DiskHandle` | AppKernel 分配的 32 位不透明盘句柄；会话级命令为 0 |
| `36` | 4 | `Flags` | 命令标志 |
| `40` | 4 | `PayloadLength` | payload 字节数 |
| `44` | 4 | `Reserved1` | 保留 |

payload 从偏移 48 开始。请求里 `Size` 必须等于实际输入长度，`PayloadLength` 必须等于 `Size - 48`，`Status`、`Flags`、`Reserved0`、`Reserved1` 必须为 0，否则 KMDF 在入口以 `STATUS_INVALID_PARAMETER` 拒绝。命令号固定位于头偏移 4（`Command`）；例如 `heartbeat=6`、`StopResponse=34`。

`SessionId` 不是授权依据：会话身份由应用打开的文件句柄绑定。KMDF 在入口要求 `QueryKmdfInfo` 的 `SessionId` 为 0、其余命令等于本文件对象会话号，不符合直接以 `STATUS_INVALID_PARAMETER` 失败；转发给 SCSI 时用该文件对象自己的会话 id 重写这个字段，SCSI 只要求它不是 0。`QueryKmdfInfo`、`Heartbeat`、`RemoveAllDisks`、`CloseSession`、`PostEventSlot` 的 `DiskHandle` 必须为 0。

## 命令号

| 值 | 命令 | 入口 | 说明 |
| --- | --- | --- | --- |
| `1` | `QueryKmdfInfo` | App → KMDF | KMDF 版本与最大盘数查询，KMDF 本地应答 |
| `2` | 保留空洞 | — | 原 `QueryScsiInfo`，已删除，不得重用；SCSI 版本只在子适配器启动上报时校验 |
| `3` | `CreateDisk` | App → KMDF → SCSI | 建盘；不带 target，盘标识用消息头 `DiskHandle`；子适配器启动上报的版本或端点形状不匹配时返回 `STATUS_REVISION_MISMATCH` |
| `4` | `RemoveDisk` | App → KMDF → SCSI | 删除指定盘（按 `DiskHandle`） |
| `5` | `RemoveAllDisks` | App → KMDF → SCSI | 删除全部盘 |
| `6` | `Heartbeat` | App → KMDF | 会话保活；KMDF 本地更新 `LastHeartbeat`、重挂看门狗并应答，不转发 SCSI |
| `7` | `NotifyDataChanged` | App → KMDF → SCSI | 通知总线数据变化 |
| `8` | `CloseSession` | App → KMDF | 关闭会话：停止准入并排空控制事务、停单元、交付记录、排空引用后完成；宿主资源随之退休，最后一个 PDO 清理才重新开放打开 |
| `23` | 保留空洞 | — | 原独立写 ACK 命令，已删除，不得重用 |
| `25` | `CancelSlot` | App → KMDF → SCSI | 按载荷 `SlotId`（建批时的 `TxId` 值）取消整批读写槽（走控制端点） |
| `27` | `PostEventSlot` | App → KMDF | 投递会话级事件通道请求（每会话最多一个挂起），KMDF 本地应答，不转发 SCSI |
| `28` | 保留空洞 | — | 原 `SubmitEventSlot`，已删除，不得重用；SCSI 不再上报事件记录 |
| `30` | 保留空洞 | — | 原 `AttachControl`，已删除，不得重用；控制端点在子适配器启动上报（`YUMEDISK_ADAPTER_STATE`）里交出 |
| `31` | `DetachControl` | KMDF → SCSI（内部） | 撤端点并停止事件回调和弹出裁决；端点未挂时幂等成功。只走直连 `SubmitRoutine` |
| `32` | `ReadBatch` | App → KMDF → SCSI | 上一批读 ack + 本批读槽 |
| `33` | `WriteBatch` | App → KMDF → SCSI | 上一批写 ack + 本批写槽 |
| `34` | `StopResponse` | App → KMDF | `StopRequest` 的处理结果（`Status` + attempt） |
| `40` | `ConfigureUnit` | KMDF → SCSI（内部） | 媒体到达：几何、只读、路径模式、section；单元进入 `Preparing`，不发总线变化 |
| `41` | `RemoveUnit` | KMDF → SCSI（内部） | 冷拔本单元，sweep 读/写队列并以 `CANCELLED` 完成系统 SRB，完成挂起的单元监视；直连 `SubmitRoutine`，不排在 StorPort 队列后面；KMDF 发送前先完成挂起的 `PrepareReady` |
| `42` | `WatchUnitStop` | KMDF → SCSI（内部） | 挂起单元监视，单元停止时完成一次 |

`Command = 0` 是 `YumeDiskCommandInvalid`，不是有效命令。`9`–`22`、`24`、`26`、`28`、`29`、`30`、`35`–`39` 未分配；其中 `20`（PostReadSlot）、`21`（PostWriteSlot）、`22`（ReadAck）、`23`（WriteAckBatch）、`24`（SubmitSlot）是已删除的旧单槽命令，`28`（SubmitEventSlot）是已删除的内部事件提交，`30`（AttachControl）是已删除的端点挂接命令，都不得重用。KMDF → SCSI 的槽命令（`ReadBatch` / `WriteBatch` / `CancelSlot` / `WatchUnitStop`）与全部控制命令（`ConfigureUnit` / `RemoveUnit` / `DetachControl` / `NotifyDataChanged`）都通过子适配器启动上报交出的控制端点 `SubmitRoutine` 直连；没有 `IOCTL_SCSI_MINIPORT` 控制路径，也没有回落。`PostEventSlot`（27）、`StopResponse`（34）只到 KMDF，由 KMDF 本地应答；SCSI 在弹出排水完成时通过 `CONFIGURE_UNIT` 交出的 `StopRoutine` 反向回调请求 KMDF 交付 `StopRequest`，没有独立的 SCSI 事件命令。

### 两段握手：PrepareReady

`CONFIGURE_UNIT` 只把 SCSI 单元推进到 `Preparing`，不发总线变化；成功后 KMDF 挂起 `WatchUnitStop`，并等待 SCSI 在 HwInitialize 创建的常驻 Prepare worker 向 KMDF 总线设备发一条可挂起的 `IOCTL_YUMEDISK_PREPARE_READY`（`METHOD_BUFFERED`，内核通道，不是 `YUMEDISK_COMMAND`）：

```c
typedef struct _YUMEDISK_PREPARE_READY {
    ULONG Size;
    ULONG Flags;          /* 0 */
    ULONGLONG AdapterFdo;
    ULONGLONG PhysicalPdo;
} YUMEDISK_PREPARE_READY;
```

KMDF 在 `CREATE_DISK` 事务里同步等待这条上报：按 `PhysicalPdo` 找到 `Configuring` 盘行，把请求挂起并唤醒建盘线程；随后在盘行锁内把 `PrepareDecision` 置成功并把盘行推进到 `Ready`，再以成功完成 `PrepareReady` 请求，最后才完成 `CREATE_DISK`。SCSI 在 `PrepareReady` 请求完成之后才把单元推进到 `Ready` 并发总线变化，因此不会跑在建盘发布之前；应用看到 `CREATE_DISK` 成功时单元已是 `Ready`。

启动上报与 `PrepareReady` 到达各最多等 30 秒（内核兜底）；关闭会话、移除或 child 消失会唤醒等待方。指令失败（SCSI 报失败、child 消失、关闭取消握手、等待超时）时 KMDF 以失败完成 `CREATE_DISK` 并回滚盘行：先以失败/取消完成挂起的 `PrepareReady`，再按拆除路径收尾；建盘失败的盘不产生 `DeviceRemoved`。

SCSI 的 `PrepareReady` 发送失败**不补发失败通知、不重试**：一次 `YdPrepareSend` 失败就把单元推进到 `Terminated`，不暴露。请求带 FDO/PDO，不带会话。

### 短控制命令

- `QUERY_KMDF_INFO`
- `CREATE_DISK`
- `REMOVE_DISK`
- `REMOVE_ALL_DISKS`
- `CLOSE_SESSION`
- `HEARTBEAT`
- `NOTIFY_DATA_CHANGED`
- `STOP_RESPONSE`

`CANCEL_SLOT` 走控制端点，不走同步短命令路径。`QUERY_SCSI_INFO` 已删除，命令号 2 保留为空洞。KMDF 本地应答的命令不碰子适配器；需要到 SCSI 的命令（`NOTIFY_DATA_CHANGED` / `STOP_RESPONSE`）与 `CONFIGURE_UNIT` / `REMOVE_UNIT` / `DETACH_CONTROL` 一样走控制端点 `SubmitRoutine`，不存在 `IOCTL_SCSI_MINIPORT` 转发。

短命令的应答写回完整消息头：`Size` 等于实际返回字节数、`PayloadLength` 等于 `Size - 48`（仅 `QueryKmdfInfo` 另有 `sizeof(YUMEDISK_KMDF_INFO)` 载荷），`Command`/`TxId`/`DiskHandle`/`Flags` 与请求一致，`Reserved0`/`Reserved1` 为 0；`QueryKmdfInfo` 的回复 `SessionId` 非零（新分配的会话号），其余命令等于请求的 `SessionId`。任一不成立按协议错误处理，不读 `Header.Status`。KMDF 本地应答的命令与同步转发（`NotifyDataChanged` 等）走同一种线协议头，成功和失败出口都写回它。

KMDF 在 IOCTL 入口、信封校验之后、命令分发之前为其余短命令取输出缓冲并统一要求 48 字节：取不到就在这条命令产生任何副作用之前以 `STATUS_BUFFER_TOO_SMALL` 让 IOCTL 本身失败；此时没有盘被删除、没有单元被停掉。这些命令的输出缓冲一旦在入口取到，KMDF 就不再有第二个取缓冲或放弃写回消息头的出口。`QueryKmdfInfo` 不经过这一步，处理器自己取输出缓冲并按 [QueryKmdfInfo](#querykmdfinfo) 的拷贝语义写回。

### 数据面命令

数据面命令只在本节定义：

- `READ_BATCH`：一条命令同时携带上一批的 ack 和本批的读槽
- `WRITE_BATCH`：一条命令同时携带上一批的 ack 和本批的写槽；写 ack 只从这里进入
- `CANCEL_SLOT`：按载荷 `SlotId` retire 整批读写槽的 owner，不完成已经发给系统的 SRB；系统 SRB 由后续 ack 或 remove/close sweep 结算。会话关闭不要求应用先发 `CANCEL_SLOT`；KMDF 在停单元之后、`Detach` 之前撤销仍活动的槽 owner（顺序见 [拆除顺序](close-invariants.md#21-拆除顺序单一来源)）
- `POST_EVENT_SLOT`：会话级事件通道，每会话最多一个挂起提交；只到 KMDF
- `StopResponse`：应用处理 `StopRequest` 后回给驱动；载荷只有 `Status` 和 attempt

独立的 `WRITE_ACK_BATCH` 命令已删除；命令号 23 保留为空洞，写 ack 只随 `WRITE_BATCH` 携带。

### 批命令的失败与重试

`READ_BATCH` / `WRITE_BATCH` 以失败状态完成时，宿主不读输出缓冲，也不重投这条命令。两侧对“受理之后还能不能失败”的答案不同：

- 写批的失败只表示**命令未被受理**（参数错误、输出缓冲太小、分配失败）。未受理时一项都不生效：没有 ack 被结算，也没有槽被填写。驱动侧受理之后一律以 `STATUS_SUCCESS` 完成——填满、冲刷、`CANCEL_SLOT`、拆除退休都走这条成功出口。
- 写批受理后的逐项结果全部在结果缓冲里：槽看 `FilledCount`，写事件终态看 `Closed[]`，ack 看逐项 2 bit 码（字段与码表见 [WRITE_BATCH](#write_batch)）。批级状态不携带任何逐项成败。
- 读批保留自己的批级失败路径与结果字段（`AckFailureCount` / `AckFailureStatus` / `AckGoneBitmap`）。单元停止 sweep、`CANCEL_SLOT`、会话关闭会在 ack 结算之后把已投读批以 `STATUS_CANCELLED` 完成；写批没有这种“结算过 ack 还报失败”的组合。两侧字段名与语义不同，不能互相套用。
- 宿主侧完成失败时不重投。写批的批级失败只可能发生在未受理；关闭撤销仍可能以 `STATUS_CANCELLED` 完成宿主请求，这一路径同样不读结果缓冲，按关闭处理（见 [close-invariants](./close-invariants.md)）。

### 私有 miniport 控制命令

`DETACH_CONTROL` / `CONFIGURE_UNIT` / `REMOVE_UNIT` / `WATCH_UNIT_STOP` 只走 `YumeDiskKMDF <-> YumeDiskSCSI`，并且全部直连子适配器启动上报交出的 `SubmitRoutine`。`DETACH_CONTROL` 撤端点并停止弹出裁决（端点未挂时幂等成功），载荷只带端点 `Size`；`CONFIGURE_UNIT` 交付媒体几何、只读、路径模式、section，以及弹出裁决例程 `StopRoutine` / `StopContext` / `Generation` / `StopCompleteRoutine`；`REMOVE_UNIT` 冷拔单元；`WATCH_UNIT_STOP` 挂起单元监视。SCSI 在弹出排水完成时调用 `StopRoutine(StopContext, Generation, Attempt, Deadline, AbortEvent, &ReplyContext, &ReplyToken)`，KMDF 登记 `StopRequest`、唤醒应用事件提交并按截止时间等 `StopResponse`，仅同意时转交应答，SCSI 裁决后调用一次 `StopCompleteRoutine`。`ATTACH_CONTROL` 已删除：控制端点随 `YUMEDISK_ADAPTER_STATE` 交出，命令号 30 保留为空洞。见 [architecture.md](./architecture.md) 的「设备发现」。

## CREATE_DISK

`CREATE_DISK` 的 payload 为 `YUMEDISK_CREATE_DISK`。盘标识只在消息头 `DiskHandle` 里（AppKernel 分配的不透明句柄），payload 不再带 target。除 `SectorSize`、`ReadOnly`、`SectorCount`、`DiskSizeBytes`、`WriteSlotBytes`、`FriendlyName` 这些盘参数外，两个字段决定数据面走哪条路径：

- `Flags`：bit0 是 `Page`，显式选择页路径。`0` 表示槽路径。
- 页路径不按容量设上限：`CREATE_DISK` 只在 section 不可引用或视图不覆盖 `DiskSizeBytes`
  时失败；页路径失败即建盘失败，不回落槽路径。
- `WriteSlotBytes`：槽路径的大槽批单槽数据容量（槽容量 = 槽头 + 该值），至少一个扇区且按扇区对齐，同时 64 KiB 小槽批也要求按扇区对齐；页路径忽略。
- `MediaSection`：只在 `Flags` 的 `Page` 位置位时解析。应用填入自己打开的 section handle；`YumeDiskKMDF` 校验对象类型、访问权（只读盘要求 `SECTION_MAP_READ`，可写盘要求 `SECTION_MAP_READ | SECTION_MAP_WRITE`）与大小并引用后，把字段替换为 `SECTION_OBJECT` 指针再转发；`YumeDiskSCSI` 把 section 映射进系统空间并从该视图直接服务读写 SRB。槽路径不解析、不校验该字段，转发时写 0。

`FriendlyName` 是应用指定的磁盘显示名：缓冲共 128 个 `WCHAR`，必须在前 128 个位置内以 NUL 结尾（即最多 127 个可见字符）。KMDF 在磁盘 PDO 出现时写到 `DEVPKEY_Device_FriendlyName`；空串表示不设置，系统回退到 INQUIRY 的 vendor/product。

同一 `DiskHandle` 仍被存活盘行占用时，`CREATE_DISK` 返回
`STATUS_OBJECT_NAME_COLLISION`；有未消费的 `StopRequest` / `DeviceRemoved` 记录时返回
`STATUS_DELETE_PENDING`，应用取走记录后才能复用同一个句柄。会话 `Closing` / `Closed` 时
所有控制命令返回 `STATUS_DELETE_PENDING`，会话 `Broken` 时返回
`STATUS_DEVICE_NOT_READY`。

同一 `DiskHandle` 的建删按盘行阶段裁决：

- `REMOVE_DISK` 先到且行不存在 → `STATUS_NOT_FOUND`，随后到达的 `CREATE_DISK` 正常继续；
- `CREATE_DISK` 尚未完成（盘行 `Starting` / `Configuring`，包括等启动上报或等 `PrepareReady`）
  → 同一句柄的 `REMOVE_DISK` 返回 `STATUS_DEVICE_BUSY`；
- `CREATE_DISK` 成功返回时单元已 `Ready`，之后 `REMOVE_DISK` 正常拆除。

不相关的盘可以完全并行建删，互不经过全局队列。应用应在 `CREATE_DISK` 返回成功后使用盘；
返回与单元暴露之间没有 `Preparing` 窗口。

## 事件通道

每会话通过一条会话级事件通道接收驱动主动上报的事件，不再按盘分配事件槽。应用用 `POST_EVENT_SLOT`（27）投递一个槽描述符，KMDF 本地应答；同一会话最多一个挂起提交，KMDF 交付一条 `YUMEDISK_DISK_EVENT` 并完成该提交后，应用再投下一条。`POST_EVENT_SLOT` 不转发 SCSI。

```c
typedef struct _YUMEDISK_EVENT_SLOT_DESCRIPTOR {
    UINT64 SessionId;   /* 必须等于消息头 SessionId */
    UINT64 SlotId;      /* 非 0，且必须等于消息头 TxId */
    UINT32 DiskHandle;  /* 0 */
    UINT32 Reserved0;   /* 0 */
    UINT64 KernelVa;    /* 0；记录写入 IOCTL 输出缓冲 */
    UINT32 Capacity;    /* 0 */
    UINT32 Flags;       /* 0 */
} YUMEDISK_EVENT_SLOT_DESCRIPTOR;

typedef struct _YUMEDISK_SUBMIT_EVENT_SLOT {
    YUMEDISK_EVENT_SLOT_DESCRIPTOR Slot;
} YUMEDISK_SUBMIT_EVENT_SLOT;

typedef struct _YUMEDISK_DISK_EVENT {
    UINT32 EventKind;
    UINT32 Flags;
    LONG Status;
    UINT32 DiskHandle;
    UINT64 Deadline;    /* StopRequest only, QueryUnbiasedInterruptTime 单位 */
} YUMEDISK_DISK_EVENT;
```

`POST_EVENT_SLOT` 的载荷长度必须等于 `sizeof(YUMEDISK_SUBMIT_EVENT_SLOT)`；参与 `InFlight` 准入，输出容量至少 `sizeof(YUMEDISK_DISK_EVENT)`；已有挂起提交时返回 `STATUS_DEVICE_BUSY`。

`EventKind` 当前有：

- `YumeDiskDiskEventDeviceRemoved`：系统移除该盘的磁盘设备（KMDF 在弹出收尾或外部停止的拆除路径生成；冷拔不发）；`Flags` 为 0
- `YumeDiskDiskEventStopRequest`：系统弹出已把在途写排空，应用做可逆准备并争取在 `Deadline` 前回 `StopResponse`。`Flags` 携带当前弹出 attempt，`Deadline` 是非偏置时间；KMDF 最多再等 3 秒且不超过该截止。超时、拒绝或失败时弹出失败、设备保留

`StopRequest` 的交付链路：SCSI flush worker 在弹出排水完成时调用 `CONFIGURE_UNIT` 交出的 `StopRoutine` 反向回调（KMDF 的 `ControlSessionRequestStop`）；KMDF 在会话锁内登记本次等待（每盘一条，`UrgentStops`），唤醒应用挂起的 `POST_EVENT_SLOT`，按 `Deadline` 等应用 `StopResponse` 或拆除/关闭中止，把决定交还 SCSI。`StopResponse` 必须与当前等待的 `DiskHandle`、`Attempt` 一致且未过期。

`DeviceRemoved` 由 KMDF 在弹出收尾或外部停止的拆除路径生成。KMDF 侧记录分两类：`UrgentStops`（正在等裁决的 `StopRequest`，每盘最多一条）与会话级待消费表 `EventPending`（固定 64 条，按 `DiskHandle` 合并，供 `DeviceRemoved` 等）。应用没有挂起 `POST_EVENT_SLOT` 时记录留在表中，下一次 `PostEventSlot` 取走；表满说明应用长期不消费生命周期事件，会话置 `Broken`。没有每盘的内部事件提交，也没有 SCSI 侧事件通道或记录队列。

提交的完成码只表示"记录已交付"：正常交付一律以 `STATUS_SUCCESS` 完成并写入 `sizeof(YUMEDISK_DISK_EVENT)` 字节；记录语义在 `EventKind` 上（记录里的 `Status` 当前为 `STATUS_SUCCESS`）。只有会话关闭、断开或表满时才以错误状态完成挂起提交且不写记录。

固定约束：

- 记录只写入 IOCTL 输出缓冲；`POST_EVENT_SLOT` 的输出缓冲在该请求挂起期间有效，驱动完成该请求后不得再写
- `YumeDiskSCSI` 不维护事件通道或事件记录（`SUBMIT_EVENT_SLOT` 已删除，命令号 28 保留为空洞）

## READ Slot 事件

```c
typedef struct _YUMEDISK_READ_SLOT_EVENT {
    UINT64 EventId;
    UINT32 DiskHandle;
    UINT32 Reserved0;
    UINT64 Lba;
    UINT32 BlockCount;
    UINT32 DataLength;
} YUMEDISK_READ_SLOT_EVENT;
```

规则：

- `EventId` 在 session 内单调递增，不复用
- 一个系统 READ SRB 就是一个事件、一个读槽，不再分段；读缓冲从扇区大小起步、按事件实际长度增长
- steady-state 下，`READ_BATCH_ACK.EventId` 应命中该单元的待读表
- 如果系统侧该 read 已经在 `SCSI` 内被取消、remove 或 session close 清掉，`READ_BATCH_ACK` 允许晚到
- late `READ_BATCH_ACK` 由 `SCSI` 判断：`EventId` 在该单元已发出的读事件范围内但已找不到，表示事件确实存在过、现已消失，结果用 `AckGoneBitmap` 标记；范围外的 `EventId` 才是真正的协议错误
- `READ_BATCH_RESULT.AckFailureCount` 只统计真正的协议失败，`AckFailureStatus` 给出第一条；gone ack 不计数，只看 `AckGoneBitmap`。宿主自己的读失败（`READ_BATCH_ACK.IoStatus` 失败或锁外拷贝异常）只让对应 READ SRB 失败，不进入这两个字段
- READ 失败只影响对应 READ SRB

## READ_BATCH

一条控制调用同时做两件事：结算上一批读的 ack，再投出下一批读槽。

```c
typedef struct _YUMEDISK_READ_BATCH {
    UINT64 KernelVa;   /* 输出缓冲基址：[RESULT][EVENT x SlotCount][data] */
    UINT32 Capacity;
    UINT32 AckCount;
    UINT32 SlotCount;
    UINT32 GroupId;    /* 投递者分组；0 表示不分组 */
} YUMEDISK_READ_BATCH;

typedef struct _YUMEDISK_READ_BATCH_ACK {
    UINT64 EventId;
    UINT64 PayloadVa;      /* 非 0 时直接从该地址拷入 SRB */
    UINT32 PayloadOffset;  /* PayloadVa 为 0 时相对输出缓冲的偏移 */
    LONG IoStatus;
    UINT32 DataLength;
    UINT32 Reserved0;
} YUMEDISK_READ_BATCH_ACK;

typedef struct _YUMEDISK_READ_BATCH_RESULT {
    UINT32 EventCount;
    UINT32 AckFailureCount;
    LONG AckFailureStatus;
    UINT32 PendingReadCount;
    UINT64 AckGoneBitmap;      /* bit i: 请求里的 ack i 对应事件已消失 */
} YUMEDISK_READ_BATCH_RESULT;
```

固定约束：

- 请求 body 为 `[YUMEDISK_READ_BATCH][AckCount × YUMEDISK_READ_BATCH_ACK]`
- 输出缓冲为 `[YUMEDISK_READ_BATCH_RESULT][SlotCount × YUMEDISK_READ_SLOT_EVENT][载荷区]`
- `AckCount == 0 && SlotCount == 0` 表示冲刷；当前实现把任何 `SlotCount == 0` 都按冲刷处理，携带的 ack 仍先结算
- 页路径单元在 `Ready` 时仍受理 `READ_BATCH`，但不填槽、不结算 ack；结果按 idle 返回（`EventCount` 为 0 并带 `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE`）。单元未 `Ready`（含 `Preparing`）时按 `STATUS_DEVICE_NOT_CONNECTED` 拒绝；页路径不使用批，宿主不应向页路径投批。
- 一批对应建批请求头里的一个 `TxId`；`CANCEL_SLOT` 把这个值放在载荷 `SlotId` 里取消整批，自己的头 `TxId` 不参与
- `EventCount` 最高位 `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE` 表示该批因没有等待读而结束，不是填满；使用计数前先掩掉这一位
- `AckGoneBitmap` 的第 i 位对应请求 ack 数组的第 i 条：该事件曾发出、现已消失，应用按此回滚；`AckFailureCount` / `AckFailureStatus` 不包含这些 ack
- `GroupId` 是投递者分组（读 worker 下标）；驱动按组轮转填批：每轮每组一格，没有更大的组就回绕到最小的组
- 读批结果保持本节三字段（`AckFailureCount` / `AckFailureStatus` / `AckGoneBitmap`）的语义；写批的逐项结果改用 2 bit `AckStatus`，两侧不对称，不能按同一口径解读

## WRITE_BATCH

一条控制调用同时提交上一批写 fragment 的 ack，并投出下一批写槽。槽内的 fragment 头固定为：

```c
typedef struct _YUMEDISK_WRITE_SLOT_HEADER {
    UINT64 EventId;
    UINT32 Seq;
    UINT32 TotalSeq;
    UINT32 DiskHandle;
    UINT32 Reserved0;
    UINT64 Lba;
    UINT32 ByteOffsetInWrite;
    UINT32 DataLength;
    UINT32 Flags;
    UINT32 Reserved1;
    UCHAR Data[1];
} YUMEDISK_WRITE_SLOT_HEADER;

typedef struct _YUMEDISK_WRITE_BATCH {
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 SlotCount;    /* 0 表示冲刷 */
    UINT32 SlotCapacity;
    UINT32 GroupId;      /* 写侧不使用；保留字段 */
    UINT32 AckCount;
    UINT32 Reserved2;
} YUMEDISK_WRITE_BATCH;

typedef struct _YUMEDISK_WRITE_CLOSED {
    UINT64 EventId;
    INT32 Status;              /* 0：事件全部成功；负 NTSTATUS：事件失败。成功和失败都交 */
    UINT32 Reserved;           /* 0 */
} YUMEDISK_WRITE_CLOSED;

typedef struct _YUMEDISK_WRITE_BATCH_RESULT {
    UINT32 FilledCount;
    UINT32 PendingWriteCount;
    UINT64 AckStatus[2];       /* 每项 2 bit ack 完成码，最多 64 项：0 已结算 / 1 事件已不在 / 2 无效 / 3 未尝试 */
    UINT32 ClosedCount;        /* 本次携带的写事件终态数，最多 32 */
    UINT32 Reserved3;          /* 0 */
    YUMEDISK_WRITE_CLOSED Closed[32];  /* 已完成原始 SRB 的写事件；成功与失败终态都交 */
} YUMEDISK_WRITE_BATCH_RESULT;
```

规则：

- 批级状态只表示命令是否被受理：未受理返回失败，一项都不生效（没有 ack 结算、没有槽填写）；驱动侧受理后一律 `STATUS_SUCCESS`，逐项结果只看结果缓冲。
- 请求 body 为 `[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`
- 输出缓冲为 `[YUMEDISK_WRITE_BATCH_RESULT][SlotCount × SlotCapacity]`
- `SlotCount == 0` 表示冲刷该单元所有未填满的批
- 写批的 `GroupId` 不参与选批：微端口按“装得下这一片的最小槽”选批，选中后在填满前保持不变；分组只用于读批
- 页路径单元仍受理 `WRITE_BATCH`，但不填槽、不结算 ack；结果按 idle 返回（`FilledCount` 为 0，`ClosedCount` 为 0，随批携带的 ack 逐项报 `3` 未尝试）
- `FilledCount` 是回程中携带数据的槽数，App 按它遍历
- `AckStatus` 的每项 2 bit 码与请求 ack 数组同序：`0` 已结算、`1` 事件已不在、`2` 无效（未知事件、重复 ack、越界、seq 未发）、`3` 未尝试（未受理的命令，或页路径不结算 ack 的 idle 结果）。码只用于发现协议违规，不参与 staging 收口；staging 只按 `Closed[].Status` 提交或回滚
- `EventId` 标识原始系统 WRITE，`Seq` 标识该 WRITE 内的 fragment 序号，`TotalSeq` 是总 fragment 数
- `EventId + Seq` 是 write fragment 的唯一定位键
- 一个 `EventId` 的结果是原子的：整笔成功或整笔失败，不存在部分 seq 成功、部分失败
- `YUMEDISK_WRITE_ACK_RANGE.Flags` 的 `DIRECT` 位表示 App 没有把 fragment 拷进介质，微端口在结算这笔 ack 时从 `SourceVa` 拷到 `MediaVa`
- `DIRECT` 当前以 dense 内存盘为主：`MediaVa` 指向 `DenseMemoryMedia` 自己的缓冲区，AppKernel 通过 `target_ptr` 取到该地址。页路径的写由单元 page worker 在 SRB 提交后异步完成，不经过这条 ack；槽路径的写（包括可写文件盘退回批量路径的写）可以用 `DIRECT`，此时 `MediaVa` 指向同一个文件映射
- `DIRECT` 拷贝只在锁内确认该 range 首次结算成功之后执行；重复 ACK 或过期 ACK 在锁内被拒绝，不会修改介质。拷贝失败不改变结算码：`AckStatus` 仍为 `0`，事件以失败 `Closed[]` 收口
- **`Closed[]` 是写事件介质的唯一终态来源。** 每条 `{EventId, Status}` 表示该 `EventId` 的原始 WRITE SRB 已完成且已发分片全部结算。首错后不再派发新分片（`NextIssueSeq` 冻结），成功与失败终态都等所有已发分片结算（ack 或失败）、且没有排水片段 / DIRECT 拷贝在飞后才进入 close 队列。只对至少发出过一个分片（`NextIssueSeq > 0`）的事件交付；宿主从没见过的事件不产生 closed。应用按 `Status` 收口：`0` 提交该事件的 staging，负值回滚/丢弃整笔 staging。应用不得再按自己收到的 seq 推断成败
- `Status` 语义：`0` 表示该事件所有已发分片都成功且系统写请求成功；负 NTSTATUS 表示事件失败（任一分片失败、SRB 失败、或未发完即被取消）
- 容量固定为 32：一批最多 32 个槽，每个槽都可能是独立事件；每次结果能带出的 closed 不少于一批能带进来的事件，单元的 close 队列才恒定有界。超出 32 条的顺延到后续结果
- 驱动在投 `StopRequest` 之前等 close 队列清空且携带终态的批完成回调返回（`WriteCloseList` 空、`WriteCloseDeliveries == 0`；见 [io-lifecycle](./io-lifecycle.md) 的顺序前提）。事件终态只等已发分片的结算，宿主须继续投批回 ack 或结束会话；拆除不等待未结算事件，未结算事件不产生 `Closed`。`Closed[]` 之后驱动不再交付该事件的分片，宿主不按晚到分片推断状态
- SCSI 在停单元 sweep 时，已投写批一律以 `STATUS_SUCCESS` 完成并照常交付当时已经产生的 `Closed[]`；未结算的作业不产生 `Closed`（拆除不等 ACK，随盘清理）。交付之后仍留在 close 队列上的记录由 sweep 释放。宿主不能指望每个事件都有终态，移除/关闭时靠 `DeviceRemoved` / close 清理剩余 staging

## 写 ACK range

写 ack 的唯一入口是 `WRITE_BATCH` 请求内的 ack 数组；独立的 `WRITE_ACK_BATCH` 命令已删除，命令号 23 保留为空洞。每个 range 的结构固定为：

```c
typedef struct _YUMEDISK_WRITE_ACK_RANGE {
    UINT64 EventId;
    UINT32 SeqBase;
    UINT32 SeqCount;
    LONG IoStatus;
    UINT32 Flags;      /* bit0: DIRECT */
    UINT64 SourceVa;   /* DIRECT 时 fragment 数据地址 */
    UINT64 MediaVa;    /* DIRECT 时介质内目标地址 */
    UINT32 DataLength; /* DIRECT 时拷贝字节数 */
    UINT32 Reserved;
} YUMEDISK_WRITE_ACK_RANGE;
```

固定规则：

- `WRITE_BATCH` 先结算请求内的 ack，再投本批写槽
- 微端口把每个 ack 的完成码写进 `YUMEDISK_WRITE_BATCH_RESULT.AckStatus`（每项 2 bit）：`0` 已结算、`1` 事件已不在、`2` 无效、`3` 未尝试。单项失败或无效不让整条控制命令失败
- 对应系统 write 已经在 `SCSI` 侧被取消、remove 或 cleanup 清掉时，ack 找不到事件但 `EventId` 在该单元已发出的写事件范围内，只回逐项码 `1`（事件已不在）；这是诊断信息，应用不用它回滚 staging。范围外的 `EventId`、重复 ack、越界等回逐项码 `2`，按协议错误记录。写事件的 staging 只按 `Closed[].Status` 收口
- ACK 必须校验 `EventId`、`SeqCount`、整数溢出、`TotalSeq`、`NextIssueSeq` 和重复 ACK
- `DIRECT` ack 的 `DataLength` 必须等于 `[SeqBase, SeqBase + SeqCount)` 覆盖的字节总数；`SeqCount > 1` 只允许这些 seq 在介质上连续，一次拷贝覆盖整段。应用不满足这条义务或跳号，属协议错误
- 正常路径下原始 SRB 在已发分片全部结算且没有排水片段 / DIRECT 拷贝在飞后完成：全部 seq 已发出且都成功才成功，否则失败（首错后不再派发新分片）；成功与失败都等已发分片结算后才把终态放入 close 队列。拆除摘链的作业不再等 ACK，只等锁外拷贝退出，且不产生 closed

## StopResponse

应用收到 `YumeDiskDiskEventStopRequest` 后做可逆准备。即使准备晚归，也提交本次决定，由 KMDF 判定是否受理：

```c
typedef struct _YUMEDISK_STOP_RESPONSE {
    LONG Status;
    UINT32 Attempt;
} YUMEDISK_STOP_RESPONSE;
```

规则：

- `DiskHandle` 在消息头里，不从载荷读取
- `Attempt` 原样回显 `StopRequest` 事件 `Flags` 中的 attempt
- `Status` 只允许 `0`、`STATUS_CANCELLED` 或 `STATUS_UNSUCCESSFUL`：`0` 表示处理成功，后两者表示拒绝/失败，设备保留；其它值或过期的 `Attempt` 返回 `STATUS_INVALID_PARAMETER`
- 处理失败时驱动按弹出失败完成 `START STOP UNIT(LoEj=1)`，设备保留
- KMDF 从登记前开始计时，最多等 3 秒。会话锁内核对盘、交付状态、attempt、中止状态和截止时间；已过期、重复或不匹配的答复返回 `STATUS_INVALID_PARAMETER`，不影响后续 attempt。
- 同意时，SCSI 在单元锁内提交 `Removing` 后才以零完成答复。复核失败返回 `STATUS_CANCELLED`。拒绝或失败时，零只确认收到答复。AK 用 `StopResult` 通知宿主。
- staging 只归应用所有；驱动不保存 staging 记录，也没有接管计数。

## Query 信息

### QueryKmdfInfo

`QueryKmdfInfo` 的 payload 为：

```c
typedef struct _YUMEDISK_KMDF_INFO {
    ULONG VersionBe;    /* YUMEDISK_COMPONENT_VERSION_BE */
    ULONG MaxDisks;     /* KMDF 单会话支持的最大盘数 */
} YUMEDISK_KMDF_INFO;
```

`VersionBe` 是 KMDF 的组件版本号。`MaxDisks` 是 KMDF 实际支持的单会话最大盘数，当前取 `CONTROL_MAX_DISKS`（等于头文件的 `YUMEDISK_MAX_DISKS`）；应用只读取响应里的值。

输出拷贝规则：

- KMDF 先在驱动本地按自己的整条响应构造数据：48 字节消息头加 `YUMEDISK_KMDF_INFO`，当前响应长度 `R = 56`。`Header.Size = R`，`PayloadLength = sizeof(YUMEDISK_KMDF_INFO)`，`VersionBe` 和 `MaxDisks` 按上述语义填写，`SessionId` 为新分配的会话号。
- 设应用输出缓冲长度为 `B`：
  - `B < R`：只把本地响应的前 `B` 字节拷进应用输出缓冲，不越界写；随后 IOCTL 以 `STATUS_BUFFER_TOO_SMALL` 失败完成。
  - `B >= R`：只写 `R` 字节到应用输出缓冲，`R` 之后的应用缓冲区保持原样，不写零也不覆盖；IOCTL 以成功完成，返回字节数为 `R`。
- 取不到非空输出缓冲时，IOCTL 以 `STATUS_BUFFER_TOO_SMALL` 失败完成，不写应用缓冲。

`AppKernel` 按 `sizeof(YUMEDISK_KMDF_INFO)` 严格校验响应长度，不兼容旧结构。旧 AppKernel 用旧缓冲长度查询新 KMDF 会得到 `STATUS_BUFFER_TOO_SMALL`，新 AppKernel 搭旧 KMDF 会因长度校验失败。不要混用不同版本的驱动、AppKernel 和客户端；失败时用安装程序完整卸载后重装。

建盘/删盘/全部删除的失败原因放在 `YUMEDISK_HEADER.Status` 里，IOCTL 本身以成功完成；不要把
NTSTATUS 直接作为 IOCTL 失败返回，否则 Win32 边界会把它压成 `ERROR_GEN_FAILURE`，
上层只能看到 `0xC0000001`。唯一让 IOCTL 本身失败的情形是入口取不到输出缓冲区（`QueryKmdfInfo` 另包括输出缓冲小于驱动响应长度），见
[短控制命令](#短控制命令) 与 [QueryKmdfInfo](#querykmdfinfo)。
`QueryKmdfInfo` / `Heartbeat` 的会话准入失败仍直接以 IOCTL 状态完成。

版本与最大盘数查询只有 `QueryKmdfInfo`。`SCSI` 是子设备，没有子设备时版本未知：不提供查询命令，
也不缓存；每次 `CreateDisk` 由 `KMDF` 校验子适配器启动时上报的版本，不匹配就以
`STATUS_REVISION_MISMATCH` 失败。

当前命令集没有独立的调试状态查询命令。宿主需要的运行状态由 `BackendRust` 已解析的快照和统计接口提供。

## 非目标

以下能力不属于当前命令集：

- 逐槽读路径；读路径只走 `READ_BATCH`
- 单槽写路径；写槽只走 `WRITE_BATCH`
- 为取消链路再加一套 App 侧反向取消命令
