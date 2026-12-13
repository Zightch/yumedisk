#pragma once

/* 单会话最多同时存在的盘。驱动按行数拒绝超限建盘；Wire 上的 DiskHandle
   是不透明 32 位 token，没有 target 空间的概念。 */
#define YUMEDISK_MAX_DISKS 16u
#define YUMEDISK_DEFAULT_SECTOR_SIZE 512u
#define YUMEDISK_MINIPORT_CONTROL_CODE 0x8001u
/* 端口驱动的超时记录。生命周期命令（建盘/拆盘/清扫）的 SRB 现在会挂起，
   交给作业槽的 worker 完成，所以这个值真的会生效：超过它端口驱动会把 SRB
   判超时。它是平台侧的兜底，不是驱动自己的活性判断——驱动不依赖它，作业由
   worker 有界完成。取 0 的含义未在公开文档中定义（文档只说明"请求可以执行
   的秒数"），不用未定义语义。 */
#define YUMEDISK_MINIPORT_TIMEOUT_SEC 3600u
#define YUMEDISK_SESSION_CLOSE_FLAG 0x00000001u
#define YUMEDISK_FRIENDLY_NAME_MAX_CHARS 128u

#define IOCTL_YUMEDISK_APP_COMMAND \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

/* IOCTL_SCSI_MINIPORT 的 SRB_IO_CONTROL.Signature：端口驱动与 miniport
   共用的路由前缀，不是版本判别手段。 */
#define YUMEDISK_MINIPORT_SIGNATURE "YMDISK1"
#define YUMEDISK_VERSION_BE(_a, _b, _c, _d) \
    ((((ULONG)(_a) & 0xffu) << 24) | \
     (((ULONG)(_b) & 0xffu) << 16) | \
     (((ULONG)(_c) & 0xffu) << 8) | \
     ((ULONG)(_d) & 0xffu))
#define YUMEDISK_VERSION_MAJOR(_versionBe) (((ULONG)(_versionBe) >> 24) & 0xffu)
#define YUMEDISK_VERSION_MINOR(_versionBe) (((ULONG)(_versionBe) >> 16) & 0xffu)
#define YUMEDISK_VERSION_PATCH(_versionBe) (((ULONG)(_versionBe) >> 8) & 0xffu)
#define YUMEDISK_VERSION_BUILD(_versionBe) ((ULONG)(_versionBe) & 0xffu)
#define YUMEDISK_COMPONENT_VERSION_BE YUMEDISK_VERSION_BE(0u, 1u, 2u, 2u)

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
 * storport 的 FDO；总线用 PhysicalPdo 匹配盘行，用 AdapterFdo 做后续同步命令。
 * UnitState 是上报时的 SCSI 单元状态；HwInitialize 结束时固定为 Creating。
 */
typedef enum _YUMEDISK_UNIT_STATE {
    YumeDiskUnitCreating = 0,
    YumeDiskUnitPreparing = 1,
    YumeDiskUnitReady = 2,
    YumeDiskUnitRemoving = 3,
    YumeDiskUnitTerminated = 4
} YUMEDISK_UNIT_STATE;

typedef struct _YUMEDISK_ADAPTER_STATE {
    ULONG Size;
    ULONG Flags;            /* YUMEDISK_ADAPTER_STATE_FLAG_READY */
    ULONG UnitState;        /* YUMEDISK_UNIT_STATE */
    ULONG VersionBe;
    LONG Status;            /* 失败时的 NTSTATUS；成功时为 0 */
    ULONGLONG AdapterFdo;
    ULONGLONG PhysicalPdo;
} YUMEDISK_ADAPTER_STATE, *PYUMEDISK_ADAPTER_STATE;

#define YUMEDISK_ADAPTER_STATE_FLAG_READY 0x00000001u

#define IOCTL_YUMEDISK_ADAPTER_STATE \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * SCSI → KMDF：ConfigureUnit 完成后由常驻 Prepare worker 发出，KMDF 在盘行
 * 进入 Ready 前挂起它，完成建盘响应后先发布 Ready、再以成功/失败/取消完成。
 * 请求用 FDO/PDO 匹配盘行，不带会话。可挂起；驱动不使用超时。
 *
 * 只有请求一种形态：SCSI 发送失败后不再补发失败通知，直接把单元推进到
 * Terminated。请求和总线通道都不可用时 KMDF 可能停在等待，由关闭会话或
 * 移除设备收尾（环境失败，不是驱动兜底路径）。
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
    /* 23 曾是独立的写 ack 命令，已删除；写 ack 只随 WRITE_BATCH 携带。
       命令号 23 保留为空洞，不得重用。 */
    YumeDiskCommandCancelSlot = 25,
    YumeDiskCommandPostEventSlot = 27,
    YumeDiskCommandSubmitEventSlot = 28,
    YumeDiskCommandAttachControl = 30,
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
} YUMEDISK_KMDF_INFO, *PYUMEDISK_KMDF_INFO;

typedef struct _YUMEDISK_CREATE_DISK {
    ULONG SectorSize;
    ULONG ReadOnly;
    /* bit0 = Page：显式路径模式。0 表示槽路径；槽路径下 MediaSection 不被解析、不校验。 */
    ULONG Flags;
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

typedef struct _YUMEDISK_REMOVE_DISK {
    ULONG DiskHandle;
    ULONG Flags;
} YUMEDISK_REMOVE_DISK, *PYUMEDISK_REMOVE_DISK;

/* 内部：KMDF → miniport。媒体到达；端口固定为 0。 */
typedef struct _YUMEDISK_CONFIGURE_UNIT {
    ULONG Flags;            /* YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE */
    ULONG SectorSize;
    ULONG ReadOnly;
    ULONG DiskHandle;       /* 槽事件/槽头里交给应用的盘标识 */
    ULONGLONG SectorCount;
    ULONGLONG DiskSizeBytes;
    ULONGLONG MediaSection; /* page：已解析的 section 对象指针 */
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
 * DiskHandle) and completes the submission. `SlotId` and `KernelVa` name the
 * buffer the record is written to; DiskHandle and Reserved0 are unused here
 * and must be zero.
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
       stable until the ack is settled); the miniport copies straight from it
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
   batches. 0 means no group. */
typedef struct _YUMEDISK_WRITE_BATCH {
    UINT64 KernelVa;     /* Output buffer base, filled in by the proxy */
    UINT32 Capacity;     /* Bytes in the output buffer, filled in by the proxy */
    UINT32 SlotCount;    /* Slots in this post; 0 is a flush */
    UINT32 SlotCapacity; /* Bytes per slot, header included */
    UINT32 GroupId;      /* Poster group; 0 = ungrouped */
    UINT32 AckCount;     /* Acks carried after this struct; 0 = none */
    UINT32 Reserved2;
} YUMEDISK_WRITE_BATCH, *PYUMEDISK_WRITE_BATCH;

#define YUMEDISK_WRITE_BATCH_MAX_SLOTS 32u
#define YUMEDISK_WRITE_BATCH_MAX_ACKS 64u
#define YUMEDISK_WRITE_BATCH_BASE_SIZE sizeof(YUMEDISK_WRITE_BATCH)

#define YUMEDISK_WRITE_BATCH_MAX_CLOSED 8u

typedef struct _YUMEDISK_WRITE_BATCH_RESULT {
    UINT32 FilledCount;      /* Slots that carry a fragment */
    /* Writes still waiting for a slot when the batch was completed. Non-zero
       means the queue is backed up past the batch size, which is the only
       sound reason for the app to grow the batch. */
    UINT32 PendingWriteCount;
    /* Ranges of this request's own ack array the miniport rejected (unknown
       event, double ack, out of range). Non-zero is a protocol failure; the
       first status is reported here so the app does not need a per-range
       result array for what is a broken-stack signal. */
    UINT32 AckFailureCount;
    LONG AckFailureStatus;
    /* Bit i set: this request's ack i referred to a write event that is gone
       (cancelled/removed). The app must discard its staging for that event.
       Index order matches the request's ack array. */
    UINT64 AckGoneBitmap;

    /* EventIds whose write SRB is complete and whose every issued fragment has
       been consumed (success or failure ack). The app may drop its terminal
       record for these EventIds; no further fragment of them will arrive.
       At most YUMEDISK_WRITE_BATCH_MAX_CLOSED ids per result; the miniport
       keeps the rest for later results. ClosedCount == 0 means none. */
    UINT32 ClosedCount;
    UINT32 Reserved3;
    UINT64 ClosedEventId[YUMEDISK_WRITE_BATCH_MAX_CLOSED];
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
       应用要在 3 秒内接管自己的 staging 并回 YumeDiskCommandStopResponse；
       驱动收到应答才完成弹出 SRB。 */
    YumeDiskDiskEventStopRequest = 2
} YUMEDISK_DISK_EVENT_KIND;

typedef struct _YUMEDISK_DISK_EVENT {
    UINT32 EventKind;
    /* StopRequest: the driver's stop attempt number. Each START STOP UNIT
       (LoEj=1) that reaches the StopRequest step takes a new value, so
       the application can tell this request from one whose 3 second window
       already expired. DeviceRemoved carries 0. The field never changes the
       wire size. */
    UINT32 Flags;
    LONG Status;
    /* 记录所属的盘。事件通道是会话级的（每会话一个挂起提交），所以盘标识
       随每条记录走，而不是随槽走。 */
    UINT32 DiskHandle;
} YUMEDISK_DISK_EVENT, *PYUMEDISK_DISK_EVENT;

/* YumeDiskCommandStopResponse payload (application -> driver).
   DiskHandle travels in the message header. Status is 0 when the application
   handled the StopRequest; any other value means it failed and the pending
   eject SRB must fail so the device stays. Attempt echoes the Flags of the
   StopRequest being answered; the driver accepts the response only while it
   is still waiting for that same attempt. */
typedef struct _YUMEDISK_STOP_RESPONSE {
    LONG Status;
    UINT32 Attempt;
} YUMEDISK_STOP_RESPONSE, *PYUMEDISK_STOP_RESPONSE;

#define YUMEDISK_STOP_RESPONSE_SIZE sizeof(YUMEDISK_STOP_RESPONSE)

/* Direct KMDF <-> miniport control endpoint.
   Every slot command travels through the SCSI miniport IOCTL by default, and
   Storport answers one such IOCTL with one contiguous bounce buffer per
   command, which dominates the kernel cost of a 4 KiB read (see
   docs/progress/2026-10-16.md). AttachControl therefore hands the
   KMDF a way to call the miniport directly: after AttachControl, the KMDF
   delivers slot commands with SubmitRoutine and the miniport reports the
   deferred ones back with the KMDF completion routine, so the steady state
   never enters Storport at all.

   SubmitRoutine returns STATUS_PENDING when the miniport kept the token and
   will call the completion routine exactly once, and any other status when the
   command was settled inline and no callback follows. Message is only valid for
   the duration of the call: a deferred command copies what it needs.

   A slot is settled from whichever context completes it, so the callback has to
   name the submission it belongs to: the submitter passes its own
   CompletionContext on every call and the miniport hands that value back
   untouched, together with the token. The endpoint therefore registers the
   routine alone - the routine is device-wide, while what it completes is
   per-submission.

   DetachRoutine is called before the endpoint goes away and afterwards the
   miniport makes no further callbacks. The KMDF only detaches once the miniport
   side has no queued slot work left for the session.

   Both commands carry YUMEDISK_CONTROL_ENDPOINT through the miniport IOCTL.
   AttachControl: the KMDF fills the fields above the divider and the miniport
   fills the ones below it. DetachControl: only Version and Size are filled, and
   the miniport reports the context it dropped. Function pointers travel as
   UINT64 so the layout cannot depend on the caller's pointer type. */
#define YUMEDISK_CONTROL_ENDPOINT_VERSION 2u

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
    UINT64 Token);

typedef VOID YUMEDISK_CONTROL_DETACH_ROUTINE(
    UINT64 MiniportContext);

typedef YUMEDISK_CONTROL_COMPLETE_ROUTINE* PYUMEDISK_CONTROL_COMPLETE_ROUTINE;
typedef YUMEDISK_CONTROL_SUBMIT_ROUTINE* PYUMEDISK_CONTROL_SUBMIT_ROUTINE;
typedef YUMEDISK_CONTROL_DETACH_ROUTINE* PYUMEDISK_CONTROL_DETACH_ROUTINE;

typedef struct _YUMEDISK_CONTROL_ENDPOINT {
    ULONG Version;
    ULONG Size;
    UINT64 CompletionRoutine;
    UINT64 MiniportContext;
    UINT64 SubmitRoutine;
    UINT64 DetachRoutine;
} YUMEDISK_CONTROL_ENDPOINT, *PYUMEDISK_CONTROL_ENDPOINT;

