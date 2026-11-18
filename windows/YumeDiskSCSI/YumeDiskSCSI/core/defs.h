#pragma once

#include <ntddk.h>
#include <storport.h>
#include <ntddscsi.h>

#include "..\..\..\shared\yumedisk_proto.h"

#define DRIVER_NAME "YumeDiskSCSI"
#define MEM_TAG 'SDmY'

/* Upper bound for one SRB transfer. Matches the AppKernel write_slot_bytes
   default of 1 MiB so that one upper layer read or write maps to one slot.
   The physical break count leaves room for a 1 MiB buffer that is not
   contiguous at 4 KiB page granularity. */
#define YUMEDISK_SCSI_MAX_TRANSFER_BYTES (1024u * 1024u)
#define YUMEDISK_SCSI_MAX_TRANSFER_PAGES 0x200u

typedef struct _REPORT_LUNS_DATA {
    UINT32 LunListLength;
    UINT32 Reserved;
    UINT64 Entry[1];
} REPORT_LUNS_DATA, *PREPORT_LUNS_DATA;

/* Who is told when a deferred slot command finally completes. The miniport IOCTL
   path completes the owning SRB through Storport, so Srb is set and the callback
   fields stay clear. The direct control endpoint has no SRB and calls back into
   the KMDF instead, with the context and token the submitter named. Command is
   the message command to echo in the SRB status. */
typedef struct _YUME_SLOT_OWNER {
    PSTORAGE_REQUEST_BLOCK Srb;
    UINT64 Token;
    UINT64 CompletionContext;
    UINT64 CompletionRoutine;
    ULONG Command;
} YUME_SLOT_OWNER, *PYUME_SLOT_OWNER;

/* One pending READ_BATCH control request. The request owns the output buffer
   named by ResultVa and completes exactly once, when its last slot is filled,
   when the app flushes it, or when the app cancels it. NextSlot is the index of
   the next event to write, so it doubles as the number of events filled.
   GroupId is the fill group its poster belongs to (see DiskDrainReadSlots). */
typedef struct _YUME_READ_BATCH {
    LIST_ENTRY Link;
    YUME_SLOT_OWNER Owner;
    UINT64 BatchId;      /* Header.TxId of the request that posted it */
    UINT64 ResultVa;
    UINT32 ResultCapacity;
    ULONG SlotCount;
    ULONG NextSlot;
    ULONG GroupId;
} YUME_READ_BATCH, *PYUME_READ_BATCH;

/* One pending WRITE_BATCH control request. Every slot of the batch lives in the
   request's output buffer at ResultVa + sizeof(RESULT) + i * SlotCapacity, and
   the request completes exactly once: when its last slot is filled, when the
   app flushes it, or when the app cancels it. NextSlot is the index of the next
   slot to write, so it doubles as the number of slots that carry data. */
typedef struct _YUME_WRITE_BATCH {
    LIST_ENTRY Link;
    YUME_SLOT_OWNER Owner;
    UINT64 BatchId;      /* Header.TxId of the request that posted it */
    UINT64 ResultVa;
    UINT32 ResultCapacity;
    ULONG SlotCount;
    ULONG SlotCapacity;
    ULONG NextSlot;
    /* 已占位、payload 还在写的槽数。批留在投递表里继续收写，只有这个计数
       归零时才能完成，否则应用可能拿到还没落地的槽。 */
    ULONG InFlight;
    /* PendingWrites 在批刚填满时的快照。完成时队列多半已经被排空，用它把
       「还有多少写等着」如实报给应用的 AIMD，否则批永远长不大。 */
    ULONG PendingAtFull;
    ULONG GroupId;
    BOOLEAN FlushRequested;
    BOOLEAN CancelRequested;
    BOOLEAN Failed;
} YUME_WRITE_BATCH, *PYUME_WRITE_BATCH;

typedef struct _YUME_DISK_QUEUE_STATE {
    KSPIN_LOCK ReadQueueLock;
    KSPIN_LOCK WriteQueueLock;
    LIST_ENTRY PostedReadBatches;
    LIST_ENTRY PendingReads;
    LIST_ENTRY PostedWriteSlots;
    LIST_ENTRY PostedWriteBatches;
    LIST_ENTRY PendingWrites;
    /* Slots still waiting to be filled by PostedReadBatches. */
    ULONG PostedReadSlotCount;
    ULONG PendingReadCount;
    ULONG PendingReadIssuedCount;
    ULONG PostedWriteSlotCount;
    ULONG PendingWriteCount;
    ULONG WriteSlotPayloadBytes;
    /* Group that was last served by DiskDrainReadSlots, so the next read goes
       to a different group and every worker keeps getting its share. */
    ULONG LastReadGroup;
} YUME_DISK_QUEUE_STATE, *PYUME_DISK_QUEUE_STATE;

typedef struct _YUME_DISK_EVENT_SLOT_STATE {
    KSPIN_LOCK Lock;
    PSTORAGE_REQUEST_BLOCK PendingSrb;
    UINT64 PendingToken;
    UINT64 PendingCompletionContext;
    UINT64 PendingCompletionRoutine;
    UINT64 SlotId;
    UINT64 KernelVa;
    UINT32 Capacity;
    UINT32 Flags;
} YUME_DISK_EVENT_SLOT_STATE, *PYUME_DISK_EVENT_SLOT_STATE;

/* Queue depth advertised for each virtual LUN. */
#define YUMEDISK_MAX_QUEUE_DEPTH 64u

/* One MDL describes at most 4 GiB - 1, so a larger dense view is locked as a
   set of page-aligned chunks. The copy still runs over one contiguous view. */
#define YUMEDISK_MEDIA_MDL_CHUNK_BYTES (1024ull * 1024ull * 1024ull)

typedef struct _YUME_DISK {
    PUCHAR Buffer;
    UINT64 Size;
    KSPIN_LOCK BufferLock;
    YUME_DISK_QUEUE_STATE Queue;
    YUME_DISK_EVENT_SLOT_STATE EventSlot;
    UINT64 SectorCount;
    UINT32 SectorSize;
    UINT32 ReadSplitBytes;
    /* Media section mapped into system space. When MediaBase is set and at
       least one chunk is locked, read and write SRBs are served from this view
       instead of the batch queue. The pages are locked at create time
       (MediaMdls), so the copy is safe in HwStartIo without a worker thread.
       MediaRundown keeps the view alive until every direct I/O has left. */
    PVOID MediaBase;
    PMDL* MediaMdls;
    ULONG MediaMdlCount;
    /* Bytes actually locked, which is also the bound the direct path checks. */
    UINT64 MediaSize;
    EX_RUNDOWN_REF MediaRundown;
    ULONG Generation;
    BOOLEAN Configured;
    BOOLEAN Present;
    BOOLEAN Removing;
    BOOLEAN ReadOnly;
    BOOLEAN PendingDataChangedUa;
} YUME_DISK, *PYUME_DISK;

#define YUME_FLUSH_ALL_TARGETS 0xFFFFFFFFu

/* SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 排队项：flush 要等该 target 已接收的
   写全部被应用 ack，不能在 HwStartIo 里阻塞，所以交给常驻 flush worker。 */
typedef struct _YUME_FLUSH_REQUEST {
    LIST_ENTRY Link;
    PVOID Srb;
    ULONG TargetId;
    ULONG TimeoutMs;
} YUME_FLUSH_REQUEST, *PYUME_FLUSH_REQUEST;

typedef struct _DEVICE_CONTEXT {
    KSPIN_LOCK SessionLock;
    /* Direct control endpoint handed over by YumeDiskKMDF, see
       YUMEDISK_CONTROL_ENDPOINT. Guarded by ControlEndpointLock. */
    KSPIN_LOCK ControlEndpointLock;
    UINT64 ControlCompletionRoutine;
    ULONG MaxTargets;
    /* flush worker */
    KSPIN_LOCK FlushLock;
    LIST_ENTRY FlushList;
    KEVENT FlushEvent;
    HANDLE FlushThreadHandle;
    PVOID FlushThreadObject;
    volatile LONG FlushStop;
    UINT64 CurrentSessionId;
    volatile LONG64 NextEventId;
    volatile LONG64 DebugProgressCounter;
    /* Settles refused by the ownership guard in DiskCompleteReadRequest /
       DiskCompleteWriteRequest: *Rejected counts objects that no longer carry
       their signature (already settled and freed), *Duplicated counts objects
       whose Completed flag was already set. Both stay zero on a healthy path;
       a non-zero value is the forensic trace of a path that would otherwise
       have completed one SRB twice. See §3 条目 5 of
       docs/tmp/todo-memory-disk-io-latency.md. */
    volatile LONG64 DebugReadCompletionsRejected;
    volatile LONG64 DebugReadDuplicated;
    volatile LONG64 DebugWriteCompletionsRejected;
    volatile LONG64 DebugWriteDuplicated;
    volatile LONG64 DebugReadRequestsQueued;
    volatile LONG64 DebugReadSlotsIssued;
    volatile LONG64 DebugReadAcksApplied;
    volatile LONG64 DebugReadRequestsCompleted;
    volatile LONG64 DebugReadRequestsFailed;
    volatile LONG64 DebugWriteRequestsQueued;
    volatile LONG64 DebugWriteFragmentsIssued;
    volatile LONG64 DebugWriteAcksApplied;
    volatile LONG64 DebugWriteRequestsCompleted;
    volatile LONG64 DebugWriteRequestsFailed;
    YUME_DISK Disk[YUMEDISK_MAX_TARGETS];
    /* Where a read got its slot: inside the register call (a read was already
       waiting) or from DiskQueueReadSrb (the slot was already posted). Kept
       behind Disk[] on purpose: adding fields in front of the array moves the
       queue spin locks onto a cache line shared with a per-I/O counter, and
       that alone costs 3x throughput on the write path. Never put a counted
       field back in front of Disk[]. */
    volatile LONG64 DebugReadPairsAtRegister;
    volatile LONG64 DebugReadPairsAtSrb;
    /* Diagnostic split of one READ_BATCH submit: the ack settle (payload copy
       plus the SRB completion it triggers) against the slot registration and
       the drain that follows. Read through YUMEDISK_PATH_PROBE; QPC per command,
       so this is a measurement build, not the shipped path. */
    volatile LONG64 DebugReadAckTicks;
    volatile LONG64 DebugReadAckSamples;
    volatile LONG64 DebugReadRegisterTicks;
    volatile LONG64 DebugReadRegisterSamples;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
