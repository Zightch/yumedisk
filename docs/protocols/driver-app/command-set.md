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
| `24` | 8 | `TxId` | 批次标识；`CANCEL_SLOT` 按它取消整批 |
| `32` | 4 | `DiskHandle` | AppKernel 分配的 32 位不透明盘句柄；会话级命令为 0 |
| `36` | 4 | `Flags` | 命令标志 |
| `40` | 4 | `PayloadLength` | payload 字节数 |
| `44` | 4 | `Reserved1` | 保留 |

payload 从偏移 48 开始；`Size` 必须覆盖头和 `PayloadLength` 声明的 payload。命令号固定位于头偏移 4（`Command`）；例如 `heartbeat=6`、`AdoptStagingAck=34`。

## 命令号

| 值 | 命令 | 入口 | 说明 |
| --- | --- | --- | --- |
| `1` | `QueryKmdfInfo` | App → KMDF | KMDF 版本查询，KMDF 本地应答 |
| `2` | 保留空洞 | — | 原 `QueryScsiInfo`，已删除，不得重用；SCSI 版本只在子适配器启动上报时校验 |
| `3` | `CreateDisk` | App → KMDF → SCSI | 建盘；不带 target，盘标识用消息头 `DiskHandle`；SCSI 上报版本不匹配时返回 `STATUS_REVISION_MISMATCH` |
| `4` | `RemoveDisk` | App → KMDF → SCSI | 删除指定盘（按 `DiskHandle`） |
| `5` | `RemoveAllDisks` | App → KMDF → SCSI | 删除全部盘 |
| `6` | `Heartbeat` | App → KMDF | 会话保活，不转发给 SCSI |
| `7` | `NotifyDataChanged` | App → KMDF → SCSI | 通知总线数据变化 |
| `23` | 保留空洞 | — | 原独立写 ACK 命令，已删除，不得重用 |
| `25` | `CancelSlot` | App → KMDF → SCSI | 按 `TxId` 取消整批读写槽 |
| `27` | `PostEventSlot` | App → KMDF | 投递会话级事件通道请求（每会话最多一个挂起） |
| `28` | `SubmitEventSlot` | KMDF → SCSI（内部） | 由 `PostEventSlot`（27）翻成的内部命令；App 不直接发送 |
| `30` | `AttachControl` | KMDF → SCSI | 注册控制端点 |
| `31` | `DetachControl` | KMDF → SCSI | 取回控制端点 |
| `32` | `ReadBatch` | App → KMDF → SCSI | 上一批读 ack + 本批读槽 |
| `33` | `WriteBatch` | App → KMDF → SCSI | 上一批写 ack + 本批写槽 |
| `34` | `AdoptStagingAck` | App → KMDF → SCSI | staging 接管结果 |

`Command = 0` 是 `YumeDiskCommandInvalid`，不是有效命令。`8`–`22`、`24`、`26`、`29` 未分配；其中 `20`（PostReadSlot）、`21`（PostWriteSlot）、`22`（ReadAck）、`24`（SubmitSlot）是已删除的旧单槽命令，不得重用。KMDF → SCSI 的槽命令（`ReadBatch` / `WriteBatch` / `SubmitEventSlot`）在 `AttachControl` 成功后走控制端点 `SubmitRoutine`；`PostEventSlot`（27）只到 KMDF，由 KMDF 应答并翻成内部的 `SubmitEventSlot`（28）。`CancelSlot` / `AdoptStagingAck` 与短控制命令一样走 miniport IOCTL。

### 短控制命令

- `QUERY_KMDF_INFO`
- `QUERY_SCSI_INFO`
- `CREATE_DISK`
- `REMOVE_DISK`
- `REMOVE_ALL_DISKS`
- `HEARTBEAT`
- `NOTIFY_DATA_CHANGED`
- `CANCEL_SLOT`
- `ADOPT_STAGING_ACK`

### 数据面命令

数据面命令只在本节定义：

- `READ_BATCH`：一条命令同时携带上一批的 ack 和本批的读槽
- `WRITE_BATCH`：一条命令同时携带上一批的 ack 和本批的写槽；写 ack 只从这里进入
- `CANCEL_SLOT`：按 `TxId` retire 整批读写槽的 owner，不完成已经发给系统的 SRB；系统 SRB 由后续 ack 或 remove/close sweep 结算
- `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT`：会话级事件通道，每会话最多一个挂起提交
- `AdoptStagingAck`：应用把系统弹出要接管的 staging 记录移入自己的缓冲后，回给驱动的结果

独立的 `WRITE_ACK_BATCH` 命令已删除；命令号 23 保留为空洞，写 ack 只随 `WRITE_BATCH` 携带。

### 私有 miniport 控制命令

`ATTACH_CONTROL` / `DETACH_CONTROL` 只走 `YumeDiskKMDF <-> YumeDiskSCSI`，用来把控制端点（`SubmitRoutine` 及配套完成例程、detach 例程）交给 miniport 或取回。见 [architecture.md](./architecture.md) 的「设备发现」。

## CREATE_DISK

`CREATE_DISK` 的 payload 为 `YUMEDISK_CREATE_DISK`。盘标识只在消息头 `DiskHandle` 里（AppKernel 分配的不透明句柄），payload 不再带 target。除 `SectorSize`、`ReadOnly`、`SectorCount`、`DiskSizeBytes` 和 `FriendlyName` 这些盘参数外，两个字段决定数据面走哪条路径：

- `ReadSplitBytes`：读分片上限。`0` 表示不按该值拆分，一笔 READ 作为单个 fragment；非 `0` 时必须不小于 `SectorSize` 且按扇区对齐。`YumeDiskSCSI` 按它把一笔 READ 拆成多个 fragment，`AppKernel` 用同一个值作为每个读批载荷槽的 stride。
- `MediaSection`：可写文件盘的 section 句柄。应用填入自己打开的 section handle；`YumeDiskKMDF` 校验对象类型并引用后，把字段替换为 `SECTION_OBJECT` 指针再转发；`YumeDiskSCSI` 把 section 映射进系统空间并从该视图直接服务读写 SRB。`0` 表示该盘继续走批量 slot/ack 路径。

`CREATE_DISK` 在该盘句柄的 `TargetRemovedPending` 为 1 时返回 `STATUS_DELETE_PENDING`，
不复用尚未被应用消费的句柄；该位只影响这一块盘。

## 事件通道

每会话通过一条会话级事件通道接收驱动主动上报的事件，不再按盘分配事件槽。`POST_EVENT_SLOT` 投递槽描述符，`SUBMIT_EVENT_SLOT` 提交同一个槽；同一会话最多一个挂起提交，驱动交付一条记录并完成该提交后，应用再投下一条：

```c
typedef struct _YUMEDISK_EVENT_SLOT_DESCRIPTOR {
    UINT64 SessionId;
    UINT64 SlotId;
    UINT32 DiskHandle;  /* 会话级通道，不使用，必须为 0 */
    UINT32 Reserved0;   /* 0.1.2.2 不使用，必须为 0 */
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 Flags;
} YUMEDISK_EVENT_SLOT_DESCRIPTOR;

typedef struct _YUMEDISK_DISK_EVENT {
    UINT32 EventKind;
    UINT32 Flags;
    LONG Status;
    UINT32 DiskHandle;  /* 该记录所属的盘句柄 */
} YUMEDISK_DISK_EVENT;
```

`EventKind` 当前有：

- `YumeDiskDiskEventTargetRemoved`：系统移除该 target 的磁盘设备
- `YumeDiskDiskEventStopPending`：系统弹出已把在途写排空，应用需要接管 staging 并回 `AdoptStagingAck`；事件的 `Flags` 携带当前弹出 attempt

`StopPending` 与 `TargetRemoved` 共用这条通道，由记录里的 `DiskHandle` 标识盘；不再有每盘的独立槽或 latch。

提交的完成码只表示“记录已交付”：正常交付一律以 `STATUS_SUCCESS` 完成，事件语义放在记录自己的 `Status` 字段（例如 `TargetRemoved` 的 `STATUS_DEVICE_DOES_NOT_EXIST`）。应用不能把记录状态当成 IOCTL 完成码；只有会话关闭时才以 `STATUS_CANCELLED` 完成挂起提交。

每盘句柄维护一个 `TargetRemovedPending`：系统移除投递时置位；应用处理完该记录、再次投递事件槽时清零——下一次 `POST_EVENT_SLOT` 就是消费确认，记录写进应用缓冲不算。该位为 1 时，用同一句柄的 `CREATE_DISK` 返回 `STATUS_DELETE_PENDING`，只影响这一块盘。

固定约束：

- `KernelVa` 只在对应 App request pending 期间有效
- `YumeDiskSCSI` 完成 slot 后不得继续使用该 VA
- `YumeDiskKMDF` 负责把 miniport completion 映射回原始 App `WDFREQUEST`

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
- steady-state 下，`READ_BATCH_ACK.EventId` 应命中该盘的 `Data.PendingReadList`
- 如果系统侧该 read 已经在 `SCSI` 内被取消、reset、remove 或 session close 清掉，`READ_BATCH_ACK` 允许晚到
- late `READ_BATCH_ACK` 由 `SCSI` 判断：`EventId` 在该 target 已发出的读事件范围内但已找不到，表示事件确实存在过、现已消失，结果用 `AckGoneBitmap` 标记；范围外的 `EventId` 才是真正的协议错误
- `READ_BATCH_RESULT.AckFailureCount` 只统计真正的协议失败，`AckFailureStatus` 给出第一条；gone ack 不计数，只看 `AckGoneBitmap`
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
- 一批对应一个 `TxId`，`CANCEL_SLOT` 按它取消整批
- `EventCount` 最高位 `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE` 表示该批因没有等待读而结束，不是填满；使用计数前先掩掉这一位
- `AckGoneBitmap` 的第 i 位对应请求 ack 数组的第 i 条：该事件曾发出、现已消失，应用按此回滚；`AckFailureCount` / `AckFailureStatus` 不包含这些 ack
- `GroupId` 是投递者分组（读 worker 下标）；驱动按组轮转填批：每轮每组一格，没有更大的组就回绕到最小的组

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
    UINT32 GroupId;      /* 投递者分组；0 表示不分组 */
    UINT32 AckCount;
    UINT32 Reserved2;
} YUMEDISK_WRITE_BATCH;

typedef struct _YUMEDISK_WRITE_BATCH_RESULT {
    UINT32 FilledCount;
    UINT32 PendingWriteCount;
    UINT32 AckFailureCount;
    LONG AckFailureStatus;
    UINT64 AckGoneBitmap;      /* bit i: 请求里的 ack i 对应事件已消失 */
} YUMEDISK_WRITE_BATCH_RESULT;
```

规则：

- 请求 body 为 `[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`
- 输出缓冲为 `[YUMEDISK_WRITE_BATCH_RESULT][SlotCount × SlotCapacity]`
- `SlotCount == 0` 表示冲刷该 target 所有未填满的批
- `FilledCount` 是回程中携带数据的槽数，App 按它遍历
- `AckGoneBitmap` 的第 i 位对应请求 ack 数组的第 i 条：该写曾发出、现已消失，应用必须回滚/丢弃该事件的 staging；`AckFailureCount` / `AckFailureStatus` 不包含这些 ack
- `EventId` 标识原始系统 WRITE，`Seq` 标识该 WRITE 内的 fragment 序号，`TotalSeq` 是总 fragment 数
- `EventId + Seq` 是 write fragment 的唯一定位键
- `YUMEDISK_WRITE_ACK_RANGE.Flags` 的 `DIRECT` 位表示 App 没有把 fragment 拷进介质，微端口在结算这笔 ack 时从 `SourceVa` 拷到 `MediaVa`
- `DIRECT` 当前以 dense 内存盘为主：`MediaVa` 指向 `DenseMemoryMedia` 自己的缓冲区，AppKernel 通过 `target_ptr` 取到该地址。可写文件盘的写由它自己的 section + media worker 在 SRB 上直接完成，不经过这条 ack；只有退回批量路径（worker 未就绪、请求超过直通上限）的写才可能用 `DIRECT`，此时 `MediaVa` 指向同一个文件映射
- `DIRECT` 拷贝只在锁内确认该 range 首次结算成功之后执行；重复 ACK 或过期 ACK 在锁内被拒绝，不会修改介质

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
- 微端口把本请求内被拒绝的 ack 数量与第一条失败状态写入 `YUMEDISK_WRITE_BATCH_RESULT.AckFailureCount` / `AckFailureStatus`；单项失败不让整条控制命令失败
- 如果对应系统 write 已经在 `SCSI` 侧被取消、remove 或 cleanup 清掉，ack 找不到事件但 `EventId` 在该 target 已发出的写事件范围内，结果用 `AckGoneBitmap` 标记为 gone；应用丢弃该 `EventId` 的 staging。范围外的 `EventId` 才是真正的协议错误
- ACK 必须校验 `EventId`、`SeqCount`、整数溢出、`TotalSeq`、`NextIssueSeq` 和重复 ACK
- 只有 `AckedCount == TotalSeq` 且没有锁外排水片段 / DIRECT 拷贝时才能完成原始 WRITE SRB

## AdoptStagingAck

应用收到 `YumeDiskDiskEventStopPending` 后，把 staging 里“已 ack、未提交”的记录移入介质自己的缓冲。接管完成后发送：

```c
typedef struct _YUMEDISK_ADOPT_STAGING_ACK {
    LONG Status;
    UINT32 AdoptedCount;
    UINT32 RemainingCount;
    UINT32 Reserved;
} YUMEDISK_ADOPT_STAGING_ACK;
```

规则：

- `DiskHandle` 在消息头里，不从载荷读取
- `Reserved` 原样回显 `StopPending` 事件 `Flags` 中的 attempt
- `Status == 0` 表示接管成功；任何其他值表示接管失败
- 接管失败时驱动按弹出失败完成 `START STOP UNIT(LoEj=1)`，设备保留
- 驱动交付 `StopPending` 后最多等 ack 3 秒；不在等待窗口内的重复 ack 或迟到 ack 不改变状态
- `AdoptedCount` / `RemainingCount` 只用于诊断，不参与驱动决策

## Query 信息

短命令的失败原因放在 `YUMEDISK_HEADER.Status` 里，IOCTL 本身以成功完成；不要把
NTSTATUS 直接作为 IOCTL 失败返回，否则 Win32 边界会把它压成 `ERROR_GEN_FAILURE`，
上层只能看到 `0xC0000001`。

版本查询只有 `QueryKmdfInfo`。`SCSI` 是子设备，没有子设备时版本未知：不提供查询命令，
也不缓存；每次 `CreateDisk` 由 `KMDF` 校验子适配器启动时上报的版本，不匹配就以
`STATUS_REVISION_MISMATCH` 失败。

当前命令集没有独立的调试状态查询命令。宿主需要的运行状态由 `BackendRust` 已解析的快照和统计接口提供。

## 非目标

以下能力不属于当前命令集：

- 逐槽读路径；读路径只走 `READ_BATCH`
- 单槽写路径；写槽只走 `WRITE_BATCH`
- 为取消链路再加一套 App 侧反向取消命令
