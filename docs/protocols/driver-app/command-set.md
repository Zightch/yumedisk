# 命令与结构

## 定位

本文档定义驱动 / App 协议中的命令分类、固定结构体和当前正式数据面命令集。

## 命令分类

协议分为两层：

- `AppKernel / 业务宿主 <-> YumeDiskKMDF` 用户态控制协议
- `YumeDiskKMDF <-> YumeDiskSCSI` 私有 miniport 协议

用户态协议可以与 miniport 私有协议保持同构，但应保留明确的结构边界。

### 短控制命令

- `QUERY_KMDF_INFO`
- `QUERY_SCSI_INFO`
- `CREATE_DISK`
- `REMOVE_DISK`
- `REMOVE_ALL_DISKS`
- `QUERY_DEBUG_STATE`

### 当前正式数据面命令

- `POST_READ_SLOT`
- `POST_WRITE_SLOT`
- `READ_ACK`
- `WRITE_ACK_BATCH`

历史背景：

- 旧 `WAIT_EVENT`
- 旧 `READ_REPLY`
- 旧 `WRITE_ACK` inline payload

都不再作为当前正式命令集保留。

## Slot 描述符

`YumeDiskKMDF` 传给 `YumeDiskSCSI` 的不应是大 payload，而是小 slot 描述符：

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

写确认统一走独立 batch：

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

## Query 信息边界

当前版本查询必须拆成独立来源：

- `QueryKmdfInfo`
- `QueryScsiInfo`

不允许继续保留一个模糊的 `QueryInfo`，把 `KMDF` 和 `SCSI` 的版本或身份混在一起。

## 当前正式非目标

以下能力不再进入当前正式命令集：

- `WAIT_EVENT` inline data
- 旧 `READ_REPLY`
- 旧 `WRITE_ACK` trailer
- 为取消链路再加一套 App 侧反向取消命令
