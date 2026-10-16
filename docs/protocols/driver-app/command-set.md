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
- `QUERY_DEBUG_STATE`

### 当前数据面命令

- `POST_READ_SLOT`：投一个空读槽，槽上不带待结算的读
- `READ_ACK_SLOT`：结算该槽上一笔读，并把同一个槽挂回去，一次命令完成两件事
- `POST_WRITE_SLOT`
- `READ_ACK`：单笔结算通道，驱动侧保留；应用侧当前只用 `READ_ACK_SLOT`
- `WRITE_ACK_BATCH`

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
- steady-state 下，`READ_ACK.EventId` 应命中 `PendingReadsByEventId`
- 如果系统侧该 read 已经在 `SCSI` 内被取消、reset、remove 或 session close 清掉，`READ_ACK` 允许晚到
- late `READ_ACK` 由 `SCSI` 判断为 stale、cancelled 或 not found，而不是要求 `App` 参与整条取消回传
- `READ_ACK.DataLength` 必须匹配 pending read，除非 `IoStatus` 为失败
- READ 失败只影响对应 READ SRB

## READ_ACK_SLOT

一次控制调用做两件事：结算该槽上一次投出去的读，再把同一个槽挂回该 target 的 posted read 队列。

```c
typedef struct _YUMEDISK_READ_ACK_SLOT {
    UINT64 EventId;
    LONG IoStatus;
    UINT32 DataLength;
    UINT32 Reserved0;
    YUMEDISK_SLOT_DESCRIPTOR Slot;
    UINT64 PayloadVa;
} YUMEDISK_READ_ACK_SLOT;
```

应用侧缓冲的布局固定为 `[YUMEDISK_READ_SLOT_EVENT][载荷]`：驱动把挂回来的槽事件写在开头，结算要用的数据放在 `YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET` 之后，`PayloadVa` 由 `YumeDiskKMDF` 按这个偏移填。规则：

- `EventId` / `IoStatus` / `DataLength` 指向该槽上一次的读，语义与 `READ_ACK` 相同
- `Slot` 是本次挂回的槽，`SlotId` 由 App 侧新取
- 槽上没有待结算的读时用 `POST_READ_SLOT`，这是启动预热阶段的唯一形式

## WRITE Slot 事件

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
```

规则：

- `EventId` 标识原始系统 WRITE
- `Seq` 标识该 WRITE 内的 fragment 序号
- `TotalSeq` 标识该 WRITE 总 fragment 数
- `EventId + Seq` 是 write fragment 的唯一定位键

## WRITE_ACK_BATCH

写确认走独立 batch：

```c
typedef struct _YUMEDISK_WRITE_ACK_RANGE {
    UINT64 EventId;
    UINT32 SeqBase;
    UINT32 SeqCount;
    LONG IoStatus;
    UINT32 Reserved;
} YUMEDISK_WRITE_ACK_RANGE;

typedef struct _YUMEDISK_WRITE_ACK_BATCH {
    UINT32 RangeCount;
    UINT32 Reserved;
    YUMEDISK_WRITE_ACK_RANGE Ranges[1];
} YUMEDISK_WRITE_ACK_BATCH;
```

固定规则：

- `POST_WRITE_SLOT` 输入 payload 固定为空，不携带 ACK trailer
- `WRITE_ACK_BATCH` 是唯一 ACK 入口
- 每个 range 独立返回失败状态；单项失败不让整条控制命令失败
- 如果对应系统 write 已经在 `SCSI` 侧被取消、remove 或 cleanup 清掉，late `WRITE_ACK_BATCH` 由 `SCSI` 逐项判定 stale、cancelled、not found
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

- `WAIT_EVENT` inline data
- 旧 `READ_REPLY`
- 旧 `WRITE_ACK` trailer
- 为取消链路再加一套 App 侧反向取消命令
