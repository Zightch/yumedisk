#pragma once

/* 单会话最多同时存在的盘。驱动按行数拒绝超限建盘；Wire 上的 DiskHandle
   是不透明 32 位 token，没有 target 空间的概念。 */
#define YUMEDISK_MAX_DISKS 16u
#define YUMEDISK_DEFAULT_SECTOR_SIZE 512u
#define YUMEDISK_FRIENDLY_NAME_MAX_CHARS 128u

#define IOCTL_YUMEDISK_APP_COMMAND \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

#define YUMEDISK_VERSION_BE(_a, _b, _c, _d) \
    ((((ULONG)(_a) & 0xffu) << 24) | \
     (((ULONG)(_b) & 0xffu) << 16) | \
     (((ULONG)(_c) & 0xffu) << 8) | \
     ((ULONG)(_d) & 0xffu))
#define YUMEDISK_VERSION_MAJOR(_versionBe) (((ULONG)(_versionBe) >> 24) & 0xffu)
#define YUMEDISK_VERSION_MINOR(_versionBe) (((ULONG)(_versionBe) >> 16) & 0xffu)
#define YUMEDISK_VERSION_PATCH(_versionBe) (((ULONG)(_versionBe) >> 8) & 0xffu)
#define YUMEDISK_VERSION_BUILD(_versionBe) ((ULONG)(_versionBe) & 0xffu)
#define YUMEDISK_COMPONENT_VERSION_BE YUMEDISK_VERSION_BE(0u, 1u, 2u, 3u)

static const GUID GUID_YUMEDISK_CONTROL = {
    0x72d587ef, 0xab50, 0x490a, { 0x9f, 0xf2, 0x90, 0x72, 0xcd, 0xe5, 0x1d, 0x42 }
};

/* 控制设备上的子→总线启动上报接口；内核侧打开，不建立会话。 */
static const GUID GUID_YUMEDISK_BUS = {
    0x2f6f4c1a, 0x7d31, 0x4a0e, { 0x9c, 0x63, 0x51, 0x0b, 0xa4, 0x8e, 0x2d, 0x77 }
};

/*
 * 子适配器（SCSI miniport）在 HwInitialize 结束时向总线发一次的启动结果。
 * 内核侧通道，只有子设备会发：PhysicalPdo 是总线给它的 PDO，AdapterFdo 是
 * storport 的 FDO；总线用 PhysicalPdo 匹配盘行，从这次成功的上报里取得
 * storport FDO 引用和 Endpoint，并一直持有到该盘的 ControlMiniportClose。
 * UnitState 是上报时的 SCSI 单元状态；HwInitialize 结束时固定为 Creating。
 * Endpoint 只在 READY 上报里有效，校验与保存都在这次上报里完成。
 */
typedef enum _YUMEDISK_UNIT_STATE {
    YumeDiskUnitCreating = 0,
    YumeDiskUnitPreparing = 1,
    YumeDiskUnitReady = 2,
    YumeDiskUnitRemoving = 3,
    YumeDiskUnitTerminated = 4
} YUMEDISK_UNIT_STATE;

#define YUMEDISK_ADAPTER_STATE_FLAG_READY 0x00000001u

#define IOCTL_YUMEDISK_ADAPTER_STATE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * SCSI → KMDF：ConfigureUnit 完成后由常驻 Prepare worker 发出，KMDF 在盘行
 * 进入 Ready 前挂起它，提交盘行并完成 PrepareReady 后才回复建盘。
 * 发送失败由 Watch 传播，移除和关闭也会唤醒建盘事务。
 */
typedef struct _YUMEDISK_PREPARE_READY {
    ULONG Size;
    ULONG Flags;            /* 保留，0 */
    ULONGLONG AdapterFdo;
    ULONGLONG PhysicalPdo;
} YUMEDISK_PREPARE_READY, *PYUMEDISK_PREPARE_READY;

#define IOCTL_YUMEDISK_PREPARE_READY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef enum _YUMEDISK_COMMAND {
    YumeDiskCommandInvalid = 0,
    YumeDiskCommandQueryKmdfInfo = 1,
    /* 2 曾是 QueryScsiInfo，已删除；SCSI 版本只在子设备启动时校验。
       命令号 2 保留为空洞，不得重用。 */
    YumeDiskCommandCreateDisk = 3,
    YumeDiskCommandRemoveDisk = 4,
    YumeDiskCommandRemoveAllDisks = 5,
    YumeDiskCommandHeartbeat = 6,
    YumeDiskCommandNotifyDataChanged = 7,
    /* Success retires all host resources. PDO cleanup may still gate open. */
    YumeDiskCommandCloseSession = 8,
    /* 23 曾是独立的写 ack 命令，已删除；写 ack 只随 WRITE_BATCH 携带。
       命令号 23 保留为空洞，不得重用。 */
    YumeDiskCommandCancelSlot = 25,
    YumeDiskCommandPostEventSlot = 27,
    /* 28 retired. Stop decisions use the per-unit reverse callback. */
    /* 30 曾是 AttachControl，已删除；控制端点在子适配器启动上报里交出。
       命令号 30 保留为空洞，不得重用。 */
    YumeDiskCommandDetachControl = 31,
    YumeDiskCommandReadBatch = 32,
    YumeDiskCommandWriteBatch = 33,
    /* 应用 → 驱动：确认 StopRequest 已处理（成功或失败）。弹出 SRB 在等这条命令。 */
    YumeDiskCommandStopResponse = 34,
    /* 内部命令：KMDF 消费应用的 CreateDisk/RemoveDisk 后转发给 miniport。
       应用命令不再原样到达 miniport。 */
    YumeDiskCommandConfigureUnit = 40,
    YumeDiskCommandRemoveUnit = 41,
    YumeDiskCommandWatchUnitStop = 42
} YUMEDISK_COMMAND;

typedef enum _YUMEDISK_SLOT_TYPE {
    YumeDiskSlotTypeInvalid = 0,
    YumeDiskSlotTypeRead = 1,
    YumeDiskSlotTypeWrite = 2
} YUMEDISK_SLOT_TYPE;

typedef enum _YUMEDISK_SLOT_FLAGS {
    YumeDiskSlotFlagNone = 0x00000000u
} YUMEDISK_SLOT_FLAGS;

typedef struct _YUMEDISK_HEADER {
    ULONG Size;
    ULONG Command;
    LONG Status;
    ULONG Reserved0;
    ULONGLONG SessionId;
    ULONGLONG TxId;
    /* 应用分配的 32 位不透明盘标识；会话级命令为 0。驱动只把它当路由键，
       不解释编码。 */
    ULONG DiskHandle;
    ULONG Flags;
    ULONG PayloadLength;
    ULONG Reserved1;
} YUMEDISK_HEADER, *PYUMEDISK_HEADER;

typedef struct _YUMEDISK_MESSAGE {
    YUMEDISK_HEADER Header;
    UCHAR Payload[1];
} YUMEDISK_MESSAGE, *PYUMEDISK_MESSAGE;

#define YUMEDISK_MESSAGE_BASE_SIZE FIELD_OFFSET(YUMEDISK_MESSAGE, Payload)

typedef struct _YUMEDISK_KMDF_INFO {
    ULONG VersionBe;
    /* KMDF 当前支持的单会话最大盘数。 */
    ULONG MaxDisks;
} YUMEDISK_KMDF_INFO, *PYUMEDISK_KMDF_INFO;

typedef struct _YUMEDISK_CREATE_DISK {
    ULONG SectorSize;
    ULONG ReadOnly;
    /* bit0 = Page：显式路径模式。0 表示槽路径；槽路径下 MediaSection 不被解析、不校验。 */
    ULONG Flags;
    ULONG WriteSlotBytes; /* Slot only. Uses the former alignment padding. */
    ULONGLONG SectorCount;
    ULONGLONG DiskSizeBytes;
    /* Media section for the page path. The app writes its section handle
       here; the KMDF resolves it to a referenced SECTION_OBJECT and passes the
       object pointer to the miniport in ConfigureUnit. The miniport maps the
       section into system space and serves read and write SRBs from that view
       without a userspace round trip. Zero means the disk keeps using the
       batch queue. 槽路径下该字段被忽略。 */
    ULONGLONG MediaSection;
    /* 磁盘对象的友好名称：KMDF 在磁盘接口到达时写到磁盘 PDO 的
       DEVPKEY_Device_FriendlyName；空串表示不设置，系统回退到 INQUIRY
       vendor/product。 */
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} YUMEDISK_CREATE_DISK, *PYUMEDISK_CREATE_DISK;

#define YUMEDISK_CREATE_DISK_FLAG_PAGE 0x00000001u
#define YUMEDISK_SMALL_WRITE_BYTES (64u * 1024u)

typedef struct _YUMEDISK_REMOVE_DISK {
    ULONG DiskHandle;
    ULONG Flags;
} YUMEDISK_REMOVE_DISK, *PYUMEDISK_REMOVE_DISK;

/* PASSIVE, called synchronously by the eject worker after draining writes.
   AbortEvent stays live through return. Deadline is unbiased time in 100 ns.
   Only SUCCESS transfers a reply to the worker. Invoke StopCompleteRoutine
   once with the opaque pair and the final unit decision, outside the lock. */
typedef LONG YUMEDISK_STOP_ROUTINE(UINT64 Context, UINT64 Generation,
    ULONG Attempt, UINT64 Deadline, UINT64 AbortEvent,
    UINT64 *ReplyContext, UINT64 *ReplyToken);
typedef YUMEDISK_STOP_ROUTINE *PYUMEDISK_STOP_ROUTINE;

/* Internal KMDF -> miniport configuration. */
typedef struct _YUMEDISK_CONFIGURE_UNIT {
    ULONG Flags;            /* YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE */
    ULONG SectorSize;
    ULONG ReadOnly;
    ULONG DiskHandle;       /* 槽事件/槽头里交给应用的盘标识 */
    ULONGLONG SectorCount;
    ULONGLONG DiskSizeBytes;
    ULONGLONG MediaSection; /* page：已解析的 section 对象指针 */
    UINT64 StopRoutine;
    UINT64 StopContext;
    UINT64 Generation;
    UINT64 StopCompleteRoutine; /* YUMEDISK_CONTROL_COMPLETE_ROUTINE */
} YUMEDISK_CONFIGURE_UNIT, *PYUMEDISK_CONFIGURE_UNIT;

#define YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE 0x00000001u

/* 内部：KMDF → miniport。冷拔本单元。 */
typedef struct _YUMEDISK_REMOVE_UNIT {
    ULONG Flags;
} YUMEDISK_REMOVE_UNIT, *PYUMEDISK_REMOVE_UNIT;

/*
 * 内部：KMDF 挂起、miniport 在单元停止时完成的异步槽（WatchUnitStop）。
 * 无载荷；完成状态 STATUS_SUCCESS 表示单元已停止，其它值表示被取消或移除。
 */

/*
 * Session-wide event channel descriptor. One submission is outstanding per
 * session; the driver delivers one YUMEDISK_DISK_EVENT (which carries its own
 * DiskHandle) and completes the submission. SessionId and SlotId echo
 * the header's SessionId and TxId. All other descriptor fields are zero.
 * The IOCTL output buffer receives the record.
 */
typedef struct _YUMEDISK_EVENT_SLOT_DESCRIPTOR {
    UINT64 SessionId;
    UINT64 SlotId;
    UINT32 DiskHandle;
    UINT32 Reserved0;
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 Flags;
} YUMEDISK_EVENT_SLOT_DESCRIPTOR, *PYUMEDISK_EVENT_SLOT_DESCRIPTOR;

typedef struct _YUMEDISK_SUBMIT_EVENT_SLOT {
    YUMEDISK_EVENT_SLOT_DESCRIPTOR Slot;
} YUMEDISK_SUBMIT_EVENT_SLOT, *PYUMEDISK_SUBMIT_EVENT_SLOT;

#define YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE sizeof(YUMEDISK_SUBMIT_EVENT_SLOT)
#define YUMEDISK_SUBMIT_EVENT_SLOT_SIZE() YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE

/* SubmitEventSlot 的整条消息长度：消息头加槽描述。 */
#define YUMEDISK_SUBMIT_EVENT_SLOT_MESSAGE_SIZE \
    (YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_SUBMIT_EVENT_SLOT))

typedef struct _YUMEDISK_CANCEL_SLOT {
    UINT64 SlotId;
    UINT32 SlotType;
    UINT32 DiskHandle;
} YUMEDISK_CANCEL_SLOT, *PYUMEDISK_CANCEL_SLOT;

typedef struct _YUMEDISK_READ_SLOT_EVENT {
    UINT64 EventId;
    UINT32 DiskHandle;
    UINT32 Reserved0;
    UINT64 Lba;
    UINT32 BlockCount;
    UINT32 DataLength;
} YUMEDISK_READ_SLOT_EVENT, *PYUMEDISK_READ_SLOT_EVENT;

/* Merged read batch: one control request carries the acks of the previous batch
   and the slots of the next one, so a read worker pays one submit round trip
   and one completion callback per N reads instead of per read. The miniport
   settles every ack first and then posts the slots, which keeps the payload
   window of each alias (app buffer -> slot -> media copy) inside one call.

   Request body: [YUMEDISK_READ_BATCH][AckCount x YUMEDISK_READ_BATCH_ACK].
   Output buffer: [YUMEDISK_READ_BATCH_RESULT][SlotCount x READ_SLOT_EVENT][data].
   Event i is written at ResultVa + sizeof(RESULT) + i * sizeof(EVENT), in slot
   order. AckCount == 0 && SlotCount == 0 is a flush: every partially filled
   batch of the target is completed right away. One batch is identified by the
   TxId of the request that created it; CancelSlot carries that value in its
   payload SlotId and cancels the whole batch by it.

   GroupId names the poster (the read worker index, constant for a worker). The
   miniport fills groups round robin and keeps each group on its head batch, so
   a worker's reads all land in the batch that worker is waiting on: a second
   context of the same worker stays a spare slot pool for the copy window
   instead of diluting the fill across both. 0 means no group, which falls back
   to plain FIFO over every batch. */
typedef struct _YUMEDISK_READ_BATCH {
    UINT64 KernelVa;   /* Output buffer base: [RESULT][EVENT x SlotCount][data] */
    UINT32 Capacity;   /* Bytes in the output buffer */
    UINT32 AckCount;
    UINT32 SlotCount;
    UINT32 GroupId;    /* Poster group; 0 = ungrouped (FIFO) */
} YUMEDISK_READ_BATCH, *PYUMEDISK_READ_BATCH;

#define YUMEDISK_READ_BATCH_MAX_ACKS 64u
#define YUMEDISK_READ_BATCH_MAX_SLOTS 64u

typedef struct _YUMEDISK_READ_BATCH_ACK {
    UINT64 EventId;
    /* Where the bytes to copy into the read live. PayloadVa != 0 means they are
       already at that address (the app's media buffer, which the app keeps
       stable through final completion of this IOCTL); the miniport copies straight from it
       and PayloadOffset is ignored. 0 means PayloadOffset into the batch output
       buffer, which is what a read that had to be materialised uses. The
       address is only dereferenced on the submitter's thread, the same trust
       the output buffer's KernelVa already relies on. */
    UINT64 PayloadVa;
    UINT32 PayloadOffset; /* relative to the output buffer base, when PayloadVa == 0 */
    LONG IoStatus;
    UINT32 DataLength;
    UINT32 Reserved0;
} YUMEDISK_READ_BATCH_ACK, *PYUMEDISK_READ_BATCH_ACK;

#define YUMEDISK_READ_BATCH_BASE_SIZE sizeof(YUMEDISK_READ_BATCH)
#define YUMEDISK_READ_BATCH_SIZE(_ackCount) \
    (YUMEDISK_READ_BATCH_BASE_SIZE + ((_ackCount) * sizeof(YUMEDISK_READ_BATCH_ACK)))

/* Dedicated ack settlement status: the event an ack refers to existed but has
   since been dropped (cancelled, removed, or otherwise gone). It is neither a
   protocol error nor a transient retry: the app must roll back/discard any
   staging it holds for the event. Gone acks are identified per index by the
   result's AckGoneBitmap; AckFailureCount/AckFailureStatus stay reserved for
   real protocol failures. */
#define YUMEDISK_STATUS_EVENT_GONE ((LONG)0xE0000201L)

typedef struct _YUMEDISK_READ_BATCH_RESULT {
    UINT32 EventCount;
    UINT32 AckFailureCount;
    LONG AckFailureStatus;
    /* Reads still waiting for a slot when this batch was completed. Non-zero
       means the queue is backed up past the batch size, which is the only
       sound reason for the app to grow it: a full batch on its own proves
       nothing at one slot, where a single read always fills it. */
    UINT32 PendingReadCount;
    /* Bit i set: this request's ack i referred to a read event that is gone.
       Index order matches the request's ack array. */
    UINT64 AckGoneBitmap;
} YUMEDISK_READ_BATCH_RESULT, *PYUMEDISK_READ_BATCH_RESULT;

/* EventCount bit: the batch was completed because no read was waiting for a
   slot, not because it filled or the app flushed it. A partial count from such
   a completion says nothing about the batch being too large, so the app must
   not shrink the batch size because of it. Mask it off before using the count. */
#define YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE 0x80000000u

/* Where the event array starts inside the output buffer. */
#define YUMEDISK_READ_BATCH_EVENT_BASE_SIZE ((UINT32)sizeof(YUMEDISK_READ_BATCH_RESULT))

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
} YUMEDISK_WRITE_SLOT_HEADER, *PYUMEDISK_WRITE_SLOT_HEADER;

#define YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE FIELD_OFFSET(YUMEDISK_WRITE_SLOT_HEADER, Data)

/* Merged write batch: one control request posts N write slots that share one
   output buffer, so the submit round trip and the completion callback are paid
   per N writes instead of per write. That is the same trade the read batch
   makes; the per-command cost of a slot completion dominates a 4 KiB write on
   this stack (see docs/progress/2026-10-19.md), so it is the only way to lift
   the random-write rows.

   Request body: [YUMEDISK_WRITE_BATCH][AckCount x YUMEDISK_WRITE_ACK_RANGE].
   Output buffer: [YUMEDISK_WRITE_BATCH_RESULT][SlotCount slots of SlotCapacity].

   The request body carries the acks of the slots this poster staged since its
   last post, exactly like the read batch. Settling them here rather than in a
   separate command removes a thread hop and a round trip from the per-write
   completion chain, which is what the Q1T1 row is made of. This piggyback is
   the only write-ack entry: the standalone write-ack command is gone and its
   command number stays reserved.

   Slot i starts at KernelVa + sizeof(RESULT) + i * SlotCapacity and is written
   exactly like a single posted write slot (header plus fragment). A batch
   completes when its last slot is filled, when the app flushes it (SlotCount ==
   0, every partially filled batch of the target comes back), or when the app
   cancels it by the creating TxId carried in CancelSlot's payload SlotId.
   RESULT.FilledCount is the number of slots that carry data
   and is what the app walks on the way back.

   SlotCapacity is carried explicitly rather than derived from Capacity because
   the buffer is sized for the largest batch the app may post while each post
   may use fewer slots (the app shrinks the batch to the offered depth).

   GroupId names the poster (the write worker index); the miniport fills the
   smallest posted batch that fits the fragment, and keeps that batch at the
   front of the list until it is full, so a post is not diluted over several
   batches. 0 means no group.

   Completion status: a batch completes with STATUS_SUCCESS once the miniport
   has accepted it, whatever happens to its slots or acks afterwards. Any other
   status means the command was not accepted and nothing in it took effect:
   no ack was settled, no slot was filled. That split is what lets the app read
   the per-item results below without having to guess how much of the command
   landed: an item's outcome is the item's own field, never the batch status. */
typedef struct _YUMEDISK_WRITE_BATCH {
    UINT64 KernelVa;     /* Output buffer base, filled in by the proxy */
    UINT32 Capacity;     /* Bytes in the output buffer, filled in by the proxy */
    UINT32 SlotCount;    /* Slots in this post; 0 is a flush */
    UINT32 SlotCapacity; /* Bytes per slot, header included */
    UINT32 GroupId;      /* 写侧不使用；保留字段，宿主照常填投递者下标 */
    UINT32 AckCount;     /* Acks carried after this struct; 0 = none */
    UINT32 Reserved2;
} YUMEDISK_WRITE_BATCH, *PYUMEDISK_WRITE_BATCH;

#define YUMEDISK_WRITE_BATCH_MAX_SLOTS 32u
#define YUMEDISK_WRITE_BATCH_MAX_ACKS 64u
#define YUMEDISK_WRITE_BATCH_BASE_SIZE sizeof(YUMEDISK_WRITE_BATCH)

/* 一条写事件的终态。closed 是写事件介质的唯一终态来源：宿主按 Status 决定
   提交还是回滚 staging，不得再按自己收到的 seq 推断成败；一条 closed 之后
   同 EventId 不会再有分片。
   容量取 32：一批最多 YUMEDISK_WRITE_BATCH_MAX_SLOTS 个槽，每个槽都可能是
   一个独立事件；每次结果能带出的 closed 不少于一批能带进来的事件，单元的
   close 队列才恒定有界。 */
#define YUMEDISK_WRITE_BATCH_MAX_CLOSED 32u

typedef struct _YUMEDISK_WRITE_CLOSED {
    UINT64 EventId;
    /* 0：该事件所有已发分片都成功，且系统写请求成功。
       负 NTSTATUS：事件失败（任一分片失败、SRB 失败、或未发完即被取消）。
       首错停止派发。成功和失败都等全部已发分片结算后交付。
       拆除时不再等 ACK，未结算事件由宿主随盘清理。 */
    INT32 Status;
    UINT32 Reserved;
} YUMEDISK_WRITE_CLOSED, *PYUMEDISK_WRITE_CLOSED;

/* 每个 ack 的完成码。索引与请求里 ack 数组同序，每项 2 bit：
   0 已结算（消费），1 事件已不在（已 closed 或单元已移除），2 无效（未知
   事件、重复 ack、越界、seq 未发），3 未尝试（未受理的命令，或页路径不结算
   ack 的 idle 结果）。
   码只用于发现协议违规；staging 的提交/回滚只按 Closed[].Status 收口。 */
#define YUMEDISK_WRITE_ACK_STATUS_SETTLED 0u
#define YUMEDISK_WRITE_ACK_STATUS_GONE 1u
#define YUMEDISK_WRITE_ACK_STATUS_INVALID 2u
#define YUMEDISK_WRITE_ACK_STATUS_UNATTEMPTED 3u

#define YUMEDISK_WRITE_ACK_STATUS_GET(_result, _index) \
    ((UINT32)(((_result)->AckStatus[(((ULONG)(_index)) >> 5) & 1u] >> \
               ((((ULONG)(_index)) & 31u) * 2u)) & 3u))

#define YUMEDISK_WRITE_ACK_STATUS_SET(_result, _index, _code) \
    ((_result)->AckStatus[(((ULONG)(_index)) >> 5) & 1u] = \
        ((_result)->AckStatus[(((ULONG)(_index)) >> 5) & 1u] & \
         ~(((UINT64)3u) << ((((ULONG)(_index)) & 31u) * 2u))) | \
        (((UINT64)(_code) & 3u) << ((((ULONG)(_index)) & 31u) * 2u)))

typedef struct _YUMEDISK_WRITE_BATCH_RESULT {
    UINT32 FilledCount;      /* Slots that carry a fragment */
    /* Writes still waiting for a slot when the batch was completed. Non-zero
       means the queue is backed up past the batch size, which is the only
       sound reason for the app to grow the batch. */
    UINT32 PendingWriteCount;
    /* 逐项 ack 完成码，每项 2 bit，最多 YUMEDISK_WRITE_BATCH_MAX_ACKS 项
       （64 项 = 128 bit = 16 字节）。用上面的 GET/SET 宏访问。 */
    UINT64 AckStatus[2];

    /* 已完成原始 SRB 且该事件所有已发分片都被消费的写事件终态。宿主按
       Status 提交或回滚 staging；最多 YUMEDISK_WRITE_BATCH_MAX_CLOSED 条，
       其余顺延到后续结果。ClosedCount == 0 表示没有。 */
    UINT32 ClosedCount;
    UINT32 Reserved3;
    YUMEDISK_WRITE_CLOSED Closed[YUMEDISK_WRITE_BATCH_MAX_CLOSED];
} YUMEDISK_WRITE_BATCH_RESULT, *PYUMEDISK_WRITE_BATCH_RESULT;

/* Where the slot array starts inside the output buffer. */
#define YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE ((UINT32)sizeof(YUMEDISK_WRITE_BATCH_RESULT))

#define YUMEDISK_WRITE_BATCH_SIZE(_slotCount, _slotCapacity) \
    ((UINT64)YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE + \
     ((UINT64)(_slotCount) * (UINT64)(_slotCapacity)))

/* `Flags` bit 0 (DIRECT): the app did not copy this fragment into the backing
   store itself. SourceVa holds the payload still sitting in the batch output
   buffer and MediaVa the destination inside the app's media buffer; the
   miniport copies one into the other while settling the ack, then completes
   the SRB. That removes the app-side copy and the deferred commit from every
   write, and it is the write-side mirror of READ_BATCH_ACK.PayloadVa.

   Both addresses are only dereferenced on the submitter's thread, in the
   submitter's process context, the same trust the output buffer's KernelVa and
   the read ack already rely on. The app keeps the source buffer untouched until
   the post carrying the ack completes, and keeps no read source lease out over
   the destination range while a direct write is in flight. */
typedef struct _YUMEDISK_WRITE_ACK_RANGE {
    UINT64 EventId;
    UINT32 SeqBase;
    UINT32 SeqCount;
    LONG IoStatus;
    UINT32 Flags;
    UINT64 SourceVa;   /* payload bytes, when DIRECT */
    UINT64 MediaVa;    /* destination in the app's media, when DIRECT */
    UINT32 DataLength; /* bytes to copy, when DIRECT */
    UINT32 Reserved;
} YUMEDISK_WRITE_ACK_RANGE, *PYUMEDISK_WRITE_ACK_RANGE;

#define YUMEDISK_WRITE_ACK_FLAG_DIRECT 0x00000001u

/* Request-body size of a write batch: the header plus its piggybacked acks.
   Distinct from YUMEDISK_WRITE_BATCH_SIZE, which sizes the output buffer. */
#define YUMEDISK_WRITE_BATCH_REQUEST_SIZE(_ackCount) \
    (YUMEDISK_WRITE_BATCH_BASE_SIZE + ((_ackCount) * sizeof(YUMEDISK_WRITE_ACK_RANGE)))

/* Upper bound on one write-ack batch in the legacy host configuration. The
   standalone command that consumed the per-range failure list is gone; the
   limit remains because AckBatchMaxRanges is still validated against it. */
#define YUMEDISK_WRITE_ACK_MAX_RANGES 128

typedef enum _YUMEDISK_DISK_EVENT_KIND {
    YumeDiskDiskEventReserved0 = 0,
    /* 系统侧把该盘的磁盘设备移除了（任务栏“安全删除硬件”等）。 */
    YumeDiskDiskEventDeviceRemoved = 1,
    /* 系统弹出（START STOP UNIT, LoEj=1）已把该 target 的在途写排空：
       应用做可逆准备并回 StopResponse。KMDF 按 Deadline 裁决，等待
       最多 3 秒，还受本次 SRB 剩余预算约束。超时拒绝弹出。 */
    YumeDiskDiskEventStopRequest = 2
} YUMEDISK_DISK_EVENT_KIND;

typedef struct _YUMEDISK_DISK_EVENT {
    UINT32 EventKind;
    /* StopRequest: the driver's stop attempt number. Each START STOP UNIT
       (LoEj=1) that reaches the StopRequest step takes a new value, so
       the application can tell this request from an expired attempt.
       DeviceRemoved carries 0. */
    UINT32 Flags;
    LONG Status;
    /* 记录所属的盘。事件通道是会话级的（每会话一个挂起提交），所以盘标识
       随每条记录走，而不是随槽走。 */
    UINT32 DiskHandle;
    UINT64 Deadline; /* StopRequest only, QueryUnbiasedInterruptTime units. */
} YUMEDISK_DISK_EVENT, *PYUMEDISK_DISK_EVENT;

/* YumeDiskCommandStopResponse payload (application -> driver).
   DiskHandle travels in the message header. Status is 0 when the application
   handled the StopRequest. CANCELLED is a veto, UNSUCCESSFUL a failure. The pending
   eject SRB fails in either case so the device stays. Attempt echoes the Flags of the
   StopRequest being answered; the driver accepts the response only while it
   is still waiting for that same attempt. For approval, reply success means
   SCSI committed Removing. For a veto or failure it acknowledges receipt. */
typedef struct _YUMEDISK_STOP_RESPONSE {
    LONG Status;
    UINT32 Attempt;
} YUMEDISK_STOP_RESPONSE, *PYUMEDISK_STOP_RESPONSE;

#define YUMEDISK_STOP_RESPONSE_SIZE sizeof(YUMEDISK_STOP_RESPONSE)

/* Direct KMDF <-> miniport control endpoint.
   The miniport hands the endpoint to the KMDF in its one start report
   (YUMEDISK_ADAPTER_STATE), so there is no per-disk attach handshake. Every
   KMDF -> SCSI command, slots and synchronous control commands alike, travels
   through SubmitRoutine; the StorPort IOCTL control path does not exist.

   SubmitRoutine returns STATUS_PENDING when the miniport kept the token and
   will call the completion routine exactly once, and any other status when the
   command was settled inline and no callback follows. Message is only valid for
   the duration of the call: a deferred command copies what it needs.

   A command is settled from whichever context completes it, so the callback has
   to name the submission it belongs to: the submitter passes its own
   CompletionContext and CompletionRoutine on every call and the miniport hands
   the context back untouched, together with the token. The routine is
   per-submission because the endpoint itself is owned by the miniport and is
   reported before any command can arrive.

   DetachControl carries Size only; the miniport withdraws the endpoint and
   closes its event channel. Function pointers travel as UINT64 so the layout
   cannot depend on the caller's pointer type. */

/* The status parameter is an NTSTATUS, spelled as LONG here: NTSTATUS is the
   same 32-bit type on both sides, but the two include sets disagree on whether
   the name exists. Kernel mode always has it; the AppKernel compiles its C
   sources with WIN32_LEAN_AND_MEAN, which drops bcrypt.h, and that is the
   header that happens to carry the user-mode typedef. Keeping the name out of
   this file lets it compile unchanged in both. */
typedef VOID YUMEDISK_CONTROL_COMPLETE_ROUTINE(
    UINT64 CompletionContext,
    UINT64 Token,
    LONG Status);

typedef LONG YUMEDISK_CONTROL_SUBMIT_ROUTINE(
    UINT64 MiniportContext,
    UINT64 CompletionContext,
    PYUMEDISK_MESSAGE Message,
    ULONG MessageSize,
    UINT64 Token,
    UINT64 CompletionRoutine);

typedef YUMEDISK_CONTROL_COMPLETE_ROUTINE* PYUMEDISK_CONTROL_COMPLETE_ROUTINE;
typedef YUMEDISK_CONTROL_SUBMIT_ROUTINE* PYUMEDISK_CONTROL_SUBMIT_ROUTINE;

typedef struct _YUMEDISK_CONTROL_ENDPOINT {
    ULONG Size;
    UINT64 MiniportContext;
    UINT64 SubmitRoutine;
} YUMEDISK_CONTROL_ENDPOINT, *PYUMEDISK_CONTROL_ENDPOINT;

/*
 * 子适配器（SCSI miniport）在 HwInitialize 结束时向总线发一次的启动结果。
 * Endpoint 按值内嵌：READY 上报里由 SCSI 填 Size/MiniportContext/
 * SubmitRoutine，KMDF 在这条上报里校验并保存。Size 覆盖整个结构，没有旧布局。
 */
typedef struct _YUMEDISK_ADAPTER_STATE {
    ULONG Size;
    ULONG Flags;            /* YUMEDISK_ADAPTER_STATE_FLAG_READY */
    ULONG UnitState;        /* YUMEDISK_UNIT_STATE */
    ULONG VersionBe;
    LONG Status;            /* 失败时的 NTSTATUS；成功时为 0 */
    ULONGLONG AdapterFdo;
    ULONGLONG PhysicalPdo;
    YUMEDISK_CONTROL_ENDPOINT Endpoint;
} YUMEDISK_ADAPTER_STATE, *PYUMEDISK_ADAPTER_STATE;

/* Wire offsets are independent of compiler tail padding. Build all three
   consumers against the same assertions when revising the protocol. */
C_ASSERT(YUMEDISK_MESSAGE_BASE_SIZE == 48);
C_ASSERT(sizeof(YUMEDISK_CREATE_DISK) == 296);
C_ASSERT(FIELD_OFFSET(YUMEDISK_CREATE_DISK, WriteSlotBytes) == 12);
C_ASSERT(FIELD_OFFSET(YUMEDISK_CREATE_DISK, FriendlyName) == 40);
C_ASSERT(sizeof(YUMEDISK_CONFIGURE_UNIT) == 72);
C_ASSERT(FIELD_OFFSET(YUMEDISK_CONFIGURE_UNIT, StopRoutine) == 40);
C_ASSERT(FIELD_OFFSET(YUMEDISK_CONFIGURE_UNIT, StopCompleteRoutine) == 64);
C_ASSERT(sizeof(YUMEDISK_DISK_EVENT) == 24);
C_ASSERT(FIELD_OFFSET(YUMEDISK_DISK_EVENT, Deadline) == 16);
C_ASSERT(sizeof(YUMEDISK_KMDF_INFO) == 8);
C_ASSERT(sizeof(YUMEDISK_STOP_RESPONSE) == 8);
C_ASSERT(sizeof(YUMEDISK_CANCEL_SLOT) == 16);
C_ASSERT(sizeof(YUMEDISK_READ_BATCH_ACK) == 32);
C_ASSERT(sizeof(YUMEDISK_READ_BATCH_RESULT) == 24);
C_ASSERT(YUMEDISK_READ_BATCH_MAX_ACKS <= sizeof(((YUMEDISK_READ_BATCH_RESULT *)0)->AckGoneBitmap) * 8);
C_ASSERT(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE == 48);
C_ASSERT(YUMEDISK_WRITE_BATCH_MAX_ACKS <= sizeof(((YUMEDISK_WRITE_BATCH_RESULT *)0)->AckStatus) * 4);
C_ASSERT(FIELD_OFFSET(YUMEDISK_WRITE_BATCH_RESULT, Closed) == 32);
C_ASSERT(sizeof(YUMEDISK_WRITE_BATCH_RESULT) == 544);
C_ASSERT(sizeof(YUMEDISK_CONTROL_ENDPOINT) == 24);
C_ASSERT(sizeof(YUMEDISK_ADAPTER_STATE) == 64);

