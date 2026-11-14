# 命令与结构

## 定位

本文档定义驱动 / App 协议中的命令分类、固定结构体和当前数据面命令集。

## 命令分类

协议分为两层：

- `AppKernel / 业务宿主 <-> YumeDiskKMDF` 用户态控制协议
- `YumeDiskKMDF <-> YumeDiskSCSI` 私有 miniport 协议

用户态协议可以与 miniport 私有协议保持同构，但应保留清楚的结构划分。

### 短控制命令

- `QUERY_KMDF_INFO`
- `QUERY_SCSI_INFO`
- `CREATE_DISK`
- `REMOVE_DISK`
- `REMOVE_ALL_DISKS`
- `HEARTBEAT`
- `NOTIFY_DATA_CHANGED`
- `QUERY_DEBUG_STATE`

### 当前数据面命令

- `READ_BATCH`：一条命令同时携带上一批的 ack 和本批的读槽
- `WRITE_BATCH`：一条命令同时携带上一批的 ack 和本批的写槽
- `WRITE_ACK_BATCH`：单独提交写 fragment 的 ack
- `POST_WRITE_SLOT`：单槽写预投；批量路径使用 `WRITE_BATCH`
- `SUBMIT_SLOT` / `CANCEL_SLOT`：单槽提交与取消
- `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT`：每盘的盘级事件槽

### 私有 miniport 控制命令

`ATTACH_CONTROL` / `DETACH_CONTROL` 只走 `YumeDiskKMDF <-> YumeDiskSCSI`，用来把控制端点（`SubmitRoutine` 及配套完成例程、detach 例程）交给 miniport 或取回。见 [architecture.md](./architecture.md) 的「设备发现」。

历史背景：

- 旧 `WAIT_EVENT`
- 旧 `READ_REPLY`
- 旧 `WRITE_ACK` inline payload

都不再保留在当前命令集中。

## Slot 描述符

`YumeDiskKMDF` 传给 `YumeDiskSCSI` 的不是大 payload，而是小 slot 描述符：

```c
typedef struct _YUMEDISK_SLOT_DESCRIPTOR {
    UINT64 SessionId;
    UINT64 SlotId;
    UINT32 SlotType;
    UINT32 TargetId;
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 Flags;
} YUMEDISK_SLOT_DESCRIPTOR;
```

固定约束：

- `KernelVa` 只在对应 App request pending 期间有效
- `YumeDiskSCSI` 完成 slot 后不得继续使用该 VA
- `YumeDiskKMDF` 负责把 miniport completion 映射回原始 App `WDFREQUEST`

## READ Slot 事件

```c
typedef struct _YUMEDISK_READ_SLOT_EVENT {
    UINT64 EventId;
    UINT32 TargetId;
    UINT32 Reserved0;
    UINT64 Lba;
    UINT32 BlockCount;
    UINT32 DataLength;
} YUMEDISK_READ_SLOT_EVENT;
```

规则：

- `EventId` 在 session 内单调递增，不复用
- steady-state 下，`READ_BATCH_ACK.EventId` 应命中 `PendingReadsByEventId`
- 如果系统侧该 read 已经在 `SCSI` 内被取消、reset、remove 或 session close 清掉，`READ_BATCH_ACK` 允许晚到
- late `READ_BATCH_ACK` 由 `SCSI` 判断为 stale、cancelled 或 not found，而不是要求 `App` 参与整条取消回传
- `READ_BATCH_RESULT.AckFailureCount` 非零表示这批里有 ack 被拒绝，`AckFailureStatus` 给出第一个失败状态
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
} YUMEDISK_READ_BATCH_RESULT;
```

固定约束：

- 请求 body 为 `[YUMEDISK_READ_BATCH][AckCount × YUMEDISK_READ_BATCH_ACK]`
- 输出缓冲为 `[YUMEDISK_READ_BATCH_RESULT][SlotCount × YUMEDISK_READ_SLOT_EVENT][载荷区]`
- `AckCount == 0 && SlotCount == 0` 表示冲刷：立即完成该 target 所有未填满的批
- 一批对应一个 `TxId`，`CANCEL_SLOT` 按它取消整批
- `EventCount` 最高位 `YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE` 表示该批因没有等待读而结束，不是填满；使用计数前先掩掉这一位
- `GroupId` 是投递者分组（读 worker 下标），驱动按组轮转填批

## WRITE_BATCH

一条控制调用同时提交上一批写 fragment 的 ack，并投出下一批写槽。槽内的 fragment 头与单槽写相同：

```c
typedef struct _YUMEDISK_WRITE_SLOT_HEADER {
    UINT64 EventId;
    UINT32 Seq;
    UINT32 TotalSeq;
    UINT32 TargetId;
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
} YUMEDISK_WRITE_BATCH_RESULT;
```

规则：

- 请求 body 为 `[YUMEDISK_WRITE_BATCH][AckCount × YUMEDISK_WRITE_ACK_RANGE]`
- 输出缓冲为 `[YUMEDISK_WRITE_BATCH_RESULT][SlotCount × SlotCapacity]`
- `SlotCount == 0` 表示冲刷该 target 所有未填满的批
- `FilledCount` 是回程中携带数据的槽数，App 按它遍历
- `EventId` 标识原始系统 WRITE，`Seq` 标识该 WRITE 内的 fragment 序号，`TotalSeq` 是总 fragment 数
- `EventId + Seq` 是 write fragment 的唯一定位键
- `YUMEDISK_WRITE_ACK_RANGE.Flags` 的 `DIRECT` 位表示 App 没有把 fragment 拷进介质，驱动在结算 ack 时从 `SourceVa` 拷到 `MediaVa`
- `DIRECT` 只用于 denseMem 直通：`MediaVa` 指向 App 的 denseMem 共享 section，SCSI 已持有该 section 的锁定视图；文件盘、稀疏盘和网络盘不走这条路径

## WRITE_ACK_BATCH

写 ack 也可以走独立 batch。`WRITE_BATCH` 携带的 ack 先结算，再投批内写槽；没有写槽可搭的 ack 使用这条命令。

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

typedef struct _YUMEDISK_WRITE_ACK_BATCH {
    UINT32 RangeCount;
    UINT32 Reserved;
    YUMEDISK_WRITE_ACK_RANGE Ranges[1];
} YUMEDISK_WRITE_ACK_BATCH;

typedef struct _YUMEDISK_WRITE_ACK_FAILURE {
    UINT32 RangeIndex;
    LONG Status;
} YUMEDISK_WRITE_ACK_FAILURE;

typedef struct _YUMEDISK_WRITE_ACK_BATCH_RESULT {
    UINT32 FailureCount;
    UINT32 Reserved;
    YUMEDISK_WRITE_ACK_FAILURE Failures[1];
} YUMEDISK_WRITE_ACK_BATCH_RESULT;
```

固定规则：

- `POST_WRITE_SLOT` 输入 payload 固定为空，不携带 ACK trailer
- 写 ack 的入口是 `WRITE_BATCH` 请求内的 ack 数组，以及独立的 `WRITE_ACK_BATCH`
- 每个 range 独立返回失败状态；单项失败不让整条控制命令失败
- 如果对应系统 write 已经在 `SCSI` 侧被取消、remove 或 cleanup 清掉，late ack 由 `SCSI` 逐项判定 stale、cancelled、not found
- ACK 必须校验 `EventId`、`SeqCount`、整数溢出、`TotalSeq`、`NextIssueSeq` 和重复 ACK
- 只有 `AckedCount == TotalSeq` 时才能完成原始 WRITE SRB

## Query 信息

当前版本查询必须拆成独立来源：

- `QueryKmdfInfo`
- `QueryScsiInfo`

不再保留一个 `QueryInfo` 把 `KMDF` 和 `SCSI` 的版本或身份混在一起。

`QUERY_DEBUG_STATE` 返回的 `YUMEDISK_DEBUG_STATE` 带一个 `YUMEDISK_PATH_PROBE` 段，记数据路径上每笔读的固定成本：`YumeDiskKMDF` 填投递侧四项，`YumeDiskSCSI` 填结算与配槽四项。它只为性能取证存在，字段清空后不承载运行语义，测量口径见 [../../tmp/todo-memory-disk-io-latency.md](../../tmp/todo-memory-disk-io-latency.md) 的 §2.2。

## 非目标

以下能力不属于当前命令集：

- 旧 `POST_READ_SLOT` / `READ_ACK_SLOT` / `READ_ACK` 逐槽读路径；读路径已改为 `READ_BATCH`
- `WAIT_EVENT` inline data
- 旧 `READ_REPLY`
- 旧 `WRITE_ACK` trailer
- 为取消链路再加一套 App 侧反向取消命令
