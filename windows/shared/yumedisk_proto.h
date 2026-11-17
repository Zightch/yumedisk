#pragma once

#define YUMEDISK_MAX_TARGETS 255u
#define YUMEDISK_MIN_TARGET_ID 0u
#define YUMEDISK_MAX_USABLE_TARGET_ID 254u
#define YUMEDISK_USABLE_TARGET_COUNT \
    (YUMEDISK_MAX_USABLE_TARGET_ID - YUMEDISK_MIN_TARGET_ID + 1u)
#define YUMEDISK_DEFAULT_SECTOR_SIZE 512u
#define YUMEDISK_MINIPORT_CONTROL_CODE 0x8001u
#define YUMEDISK_MINIPORT_TIMEOUT_SEC 3600u
#define YUMEDISK_SESSION_CLOSE_FLAG 0x00000001u
#define YUMEDISK_FRIENDLY_NAME_MAX_CHARS 128u

#define IOCTL_YUMEDISK_APP_COMMAND \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

/* 实验用：让 KMDF 对指定物理盘发起 IoRequestDeviceEject，并等待一个
   target device change 通知。仅用于 E2 对比，验证完成后删除。 */
#define IOCTL_YUMEDISK_TEST_EJECT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x9A0, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _YUMEDISK_TEST_EJECT_REQUEST {
    ULONG DiskNumber;
    ULONG TimeoutMs;
} YUMEDISK_TEST_EJECT_REQUEST, *PYUMEDISK_TEST_EJECT_REQUEST;

typedef struct _YUMEDISK_TEST_EJECT_RESULT {
    /* 0 超时无通知，1 query-remove，2 remove complete，3 remove cancelled */
    ULONG EventKind;
    ULONG ElapsedMs;
    LONG LastStatus;
    ULONG Reserved;
} YUMEDISK_TEST_EJECT_RESULT, *PYUMEDISK_TEST_EJECT_RESULT;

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
#define YUMEDISK_COMPONENT_VERSION_BE YUMEDISK_VERSION_BE(0u, 1u, 2u, 0u)

static const GUID GUID_YUMEDISK_CONTROL = {
    0x72d587ef, 0xab50, 0x490a, { 0x9f, 0xf2, 0x90, 0x72, 0xcd, 0xe5, 0x1d, 0x42 }
};

typedef enum _YUMEDISK_COMMAND {
    YumeDiskCommandInvalid = 0,
    YumeDiskCommandQueryKmdfInfo = 1,
    YumeDiskCommandQueryScsiInfo = 2,
    YumeDiskCommandCreateDisk = 3,
    YumeDiskCommandRemoveDisk = 4,
    YumeDiskCommandRemoveAllDisks = 5,
    YumeDiskCommandHeartbeat = 6,
    YumeDiskCommandNotifyDataChanged = 7,
    YumeDiskCommandPostWriteSlot = 21,
    YumeDiskCommandWriteAckBatch = 23,
    YumeDiskCommandSubmitSlot = 24,
    YumeDiskCommandCancelSlot = 25,
    YumeDiskCommandQueryDebugState = 26,
    YumeDiskCommandPostEventSlot = 27,
    YumeDiskCommandSubmitEventSlot = 28,
    YumeDiskCommandAttachControl = 30,
    YumeDiskCommandDetachControl = 31,
    YumeDiskCommandReadBatch = 32,
    YumeDiskCommandWriteBatch = 33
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
    ULONG TargetId;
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

typedef struct _YUMEDISK_SCSI_INFO {
    ULONG VersionBe;
    CHAR AdapterSignature[8];
} YUMEDISK_SCSI_INFO, *PYUMEDISK_SCSI_INFO;

typedef struct _YUMEDISK_CREATE_DISK {
    ULONG TargetId;
    ULONG SectorSize;
    ULONG ReadOnly;
    ULONG ReadSplitBytes;
    ULONGLONG SectorCount;
    ULONGLONG DiskSizeBytes;
    /* Media section for the direct path. The app writes its section handle
       here; the KMDF resolves it to a referenced SECTION_OBJECT and replaces
       the field before forwarding. The miniport maps the section into system
       space and serves read and write SRBs from that view without a userspace
       round trip. Zero means the disk keeps using the batch queue. */
    ULONGLONG MediaSection;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} YUMEDISK_CREATE_DISK, *PYUMEDISK_CREATE_DISK;

typedef struct _YUMEDISK_REMOVE_DISK {
    ULONG TargetId;
    ULONG Flags;
} YUMEDISK_REMOVE_DISK, *PYUMEDISK_REMOVE_DISK;

typedef struct _YUMEDISK_SLOT_DESCRIPTOR {
    UINT64 SessionId;
    UINT64 SlotId;
    UINT32 SlotType;
    UINT32 TargetId;
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 Flags;
} YUMEDISK_SLOT_DESCRIPTOR, *PYUMEDISK_SLOT_DESCRIPTOR;

typedef struct _YUMEDISK_SUBMIT_SLOT {
    YUMEDISK_SLOT_DESCRIPTOR Slot;
} YUMEDISK_SUBMIT_SLOT, *PYUMEDISK_SUBMIT_SLOT;

#define YUMEDISK_SUBMIT_SLOT_BASE_SIZE sizeof(YUMEDISK_SUBMIT_SLOT)
#define YUMEDISK_SUBMIT_SLOT_SIZE() YUMEDISK_SUBMIT_SLOT_BASE_SIZE

typedef struct _YUMEDISK_EVENT_SLOT_DESCRIPTOR {
    UINT64 SessionId;
    UINT64 SlotId;
    UINT32 TargetId;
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
    UINT32 TargetId;
} YUMEDISK_CANCEL_SLOT, *PYUMEDISK_CANCEL_SLOT;

typedef struct _YUMEDISK_READ_SLOT_EVENT {
    UINT64 EventId;
    UINT32 TargetId;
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
   batch of the target is completed right away. One batch carries one TxId, and
   CancelSlot cancels the whole batch by it.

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

typedef struct _YUMEDISK_READ_BATCH_RESULT {
    UINT32 EventCount;
    UINT32 AckFailureCount;
    LONG AckFailureStatus;
    /* Reads still waiting for a slot when this batch was completed. Non-zero
       means the queue is backed up past the batch size, which is the only
       sound reason for the app to grow it: a full batch on its own proves
       nothing at one slot, where a single read always fills it. */
    UINT32 PendingReadCount;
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
    UINT32 TargetId;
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
   separate WriteAckBatch command removes a thread hop and a round trip from the
   per-write completion chain, which is what the Q1T1 row is made of. The
   standalone WriteAckBatch command stays supported for anyone that has acks
   without a post to ride on.

   Slot i starts at KernelVa + sizeof(RESULT) + i * SlotCapacity and is written
   exactly like a single posted write slot (header plus fragment). A batch
   completes when its last slot is filled, when the app flushes it (SlotCount ==
   0, every partially filled batch of the target comes back), or when the app
   cancels it by TxId. RESULT.FilledCount is the number of slots that carry data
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

typedef struct _YUMEDISK_WRITE_ACK_BATCH {
    UINT32 RangeCount;
    UINT32 Reserved;
    YUMEDISK_WRITE_ACK_RANGE Ranges[1];
} YUMEDISK_WRITE_ACK_BATCH, *PYUMEDISK_WRITE_ACK_BATCH;

#define YUMEDISK_WRITE_ACK_BATCH_BASE_SIZE FIELD_OFFSET(YUMEDISK_WRITE_ACK_BATCH, Ranges)
#define YUMEDISK_WRITE_ACK_BATCH_SIZE(_rangeCount) \
    (YUMEDISK_WRITE_ACK_BATCH_BASE_SIZE + ((_rangeCount) * sizeof(YUMEDISK_WRITE_ACK_RANGE)))

/* Request-body size of a write batch: the header plus its piggybacked acks.
   Distinct from YUMEDISK_WRITE_BATCH_SIZE, which sizes the output buffer. */
#define YUMEDISK_WRITE_BATCH_REQUEST_SIZE(_ackCount) \
    (YUMEDISK_WRITE_BATCH_BASE_SIZE + ((_ackCount) * sizeof(YUMEDISK_WRITE_ACK_RANGE)))

/* Upper bound on one ack batch. The miniport keeps the failure entries of a
   batch on the stack, so it never allocates non-paged pool per ack; the host's
   AckBatchMaxRanges must not exceed this. */
#define YUMEDISK_WRITE_ACK_MAX_RANGES 128

typedef struct _YUMEDISK_WRITE_ACK_FAILURE {
    UINT32 RangeIndex;
    LONG Status;
} YUMEDISK_WRITE_ACK_FAILURE, *PYUMEDISK_WRITE_ACK_FAILURE;

typedef struct _YUMEDISK_WRITE_ACK_BATCH_RESULT {
    UINT32 FailureCount;
    UINT32 Reserved;
    YUMEDISK_WRITE_ACK_FAILURE Failures[1];
} YUMEDISK_WRITE_ACK_BATCH_RESULT, *PYUMEDISK_WRITE_ACK_BATCH_RESULT;

#define YUMEDISK_WRITE_ACK_BATCH_RESULT_BASE_SIZE FIELD_OFFSET(YUMEDISK_WRITE_ACK_BATCH_RESULT, Failures)
#define YUMEDISK_WRITE_ACK_BATCH_RESULT_SIZE(_failureCount) \
    (YUMEDISK_WRITE_ACK_BATCH_RESULT_BASE_SIZE + ((_failureCount) * sizeof(YUMEDISK_WRITE_ACK_FAILURE)))

typedef enum _YUMEDISK_DISK_EVENT_KIND {
    YumeDiskDiskEventReserved0 = 0
} YUMEDISK_DISK_EVENT_KIND;

typedef struct _YUMEDISK_DISK_EVENT {
    UINT32 EventKind;
    UINT32 Flags;
    LONG Status;
    UINT32 Reserved0;
} YUMEDISK_DISK_EVENT, *PYUMEDISK_DISK_EVENT;

/* Direct KMDF <-> miniport control endpoint.
   Every slot command travels through the SCSI miniport IOCTL by default, and
   Storport answers one such IOCTL with one contiguous bounce buffer per
   command, which dominates the kernel cost of a 4 KiB read (see
   docs/tmp/todo-memory-disk-io-latency.md). AttachControl therefore hands the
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

/* Fixed per-read cost breakdown of the data path. All fields are QPC tick
   accumulators; divide by the matching sample count for a mean. YumeDiskKMDF
   fills the first four, YumeDiskSCSI fills the last four.

   SubmitQueueTicks and IrpPrepTicks belonged to the work item and IRP that used
   to carry a slot command, and stay zero now that slots go through the direct
   control endpoint; CallDriverTicks is the SubmitRoutine round trip instead of
   IoCallDriver. */
typedef struct _YUMEDISK_PATH_PROBE {
    UINT64 Samples;            /* Slot submissions counted into the accumulators */
    UINT64 SubmitQueueTicks;   /* Queue stamp until the work item runs (unused) */
    UINT64 IrpPrepTicks;       /* IoAllocateIrp until the stack is filled in (unused) */
    UINT64 CallDriverTicks;    /* SubmitRoutine round trip */
    UINT64 CompletionTicks;    /* Completion routine until the app request completes */
    UINT64 AckApplyTicks;      /* Miniport settles the previous read of a merged command */
    UINT64 AckApplySamples;
    UINT64 PairTicks;          /* Miniport registers a read slot, including any pairing it drains */
    UINT64 PairSamples;
} YUMEDISK_PATH_PROBE, *PYUMEDISK_PATH_PROBE;

typedef struct _YUMEDISK_DEBUG_STATE {
    UINT64 ActiveSessionId;
    UINT64 ProgressCounter;
    UINT64 ReadRequestsQueued;
    UINT64 ReadSlotsIssued;
    UINT64 ReadAcksApplied;
    UINT64 ReadRequestsCompleted;
    UINT64 ReadRequestsFailed;
    UINT64 WriteRequestsQueued;
    UINT64 WriteFragmentsIssued;
    UINT64 WriteAcksApplied;
    UINT64 WriteRequestsCompleted;
    UINT64 WriteRequestsFailed;
    /* Settles refused by the miniport ownership guard: ReadCompletionsRejected
       and WriteCompletionsRejected count requests that no longer carried their
       signature, ReadDuplicated and WriteDuplicated count requests whose
       Completed flag was already set. All four are zero on a healthy path. */
    UINT64 ReadCompletionsRejected;
    UINT64 ReadDuplicated;
    UINT64 WriteCompletionsRejected;
    UINT64 WriteDuplicated;
    /* Where a queued read got its slot. A slot registered while a read is
       already waiting is paired inside the register call (merged READ_ACK_SLOT
       or plain POST_READ_SLOT); a slot already posted when the read SRB arrives
       is paired from DiskQueueReadSrb. ReadPairsAtRegister + ReadPairsAtSrb is
       ReadSlotsIssued. */
    UINT64 ReadPairsAtRegister;
    UINT64 ReadPairsAtSrb;
    UINT32 PostedReadSlots;
    UINT32 PendingReads;
    UINT32 PendingReadsIssued;
    UINT32 PostedWriteSlots;
    UINT32 PendingWrites;
    UINT32 PendingWriteFragmentsIssued;
    UINT32 PendingWriteFragmentsAcked;
    UINT32 Reserved;
    YUMEDISK_PATH_PROBE PathProbe;
} YUMEDISK_DEBUG_STATE, *PYUMEDISK_DEBUG_STATE;
