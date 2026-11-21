#pragma once

#include <windows.h>
#include <winioctl.h>
#include <stddef.h>

#include "appkernel.h"
#include "yumedisk_proto.h"

typedef struct AK_RESPONSE_QUEUE {
    UINT32 InitialCapacity;
    AK_RESPONSE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    HANDLE WaitEvent;
} AK_RESPONSE_QUEUE;

typedef struct AK_SESSION_NOTICE_QUEUE {
    UINT32 InitialCapacity;
    AK_SESSION_NOTICE* Items;
    UINT32 Capacity;
    UINT32 Head;
    UINT32 Count;
    BOOLEAN BrokenQueued;
    HANDLE WaitEvent;
} AK_SESSION_NOTICE_QUEUE;

typedef struct AK_DISK_WORKER_CONTEXT {
    struct AK_DISK* Disk;
    UINT32 WorkerIndex;
    UINT32 WorkerKind;
    UINT32 SlotCount;
} AK_DISK_WORKER_CONTEXT;

typedef struct AK_WRITE_ACK_NODE AK_WRITE_ACK_NODE;
typedef struct AK_WRITE_EVENT_RECORD AK_WRITE_EVENT_RECORD;

struct AK_SESSION {
    AK_OPEN_PARAMS OpenParams;
    AK_SESSION_STATE State;
    AK_SESSION_STATS Stats;
    AK_RESPONSE_QUEUE ResponseQueue;
    AK_SESSION_NOTICE_QUEUE SessionNoticeQueue;
    SRWLOCK Lock;
    HANDLE ControlFile;
    HANDLE StopEvent;
    HANDLE HeartbeatThread;
    YUMEDISK_KMDF_INFO KmdfInfo;
    YUMEDISK_SCSI_INFO ScsiInfo;
    struct AK_DISK* DiskListHead;
    UINT64 NextDiskRuntimeId;
    UINT64 NextTxId;
};

struct AK_DISK {
    struct AK_SESSION* Session;
    AK_DISK_PARAMS Params;
    AK_DISK_OPS DiskOps;
    void* DiskCtx;
    AK_DISK_STATE State;
    AK_DISK_STATS Stats;
    SRWLOCK Lock;
    HANDLE StopEvent;
    HANDLE* ReadWorkerThreads;
    HANDLE* WriteWorkerThreads;
    AK_DISK_WORKER_CONTEXT* ReadWorkerContexts;
    AK_DISK_WORKER_CONTEXT* WriteWorkerContexts;
    HANDLE AckFlusherThread;
    AK_DISK_WORKER_CONTEXT AckFlusherContext;
    HANDLE EventWorkerThread;
    AK_DISK_WORKER_CONTEXT EventWorkerContext;
    HANDLE WriteAckWakeEvent;
    SRWLOCK WriteAckLock;
    AK_WRITE_ACK_NODE* WriteAckHead;
    AK_WRITE_ACK_NODE* WriteAckTail;
    UINT32 PendingWriteAckCount;
    SRWLOCK WriteTrackLock;
    AK_WRITE_EVENT_RECORD* ActiveWriteEvents;
    AK_WRITE_EVENT_RECORD* FinalizedWriteEventsHead;
    AK_WRITE_EVENT_RECORD* FinalizedWriteEventsTail;
    UINT32 FinalizedWriteEventCount;
    UINT32 PrimedReadSlotDepth;
    /* Slots one read worker asks for per batch. Starts at
       min(YUMEDISK_READ_BATCH_MAX_SLOTS, ceil(QueueDepth / ReadWorkerCount)) and
       then follows AIMD: a flush that comes back with fewer events than the
       batch had slots proves the configured batch is larger than the real
       concurrency, so it is lowered; a batch that fills grows it back by one,
       up to the per-worker capacity. Grow is held off for a while after a
       shrink because probing with one extra slot costs a full 10 ms wait when
       the concurrency is really one, which would otherwise keep Q1 bouncing
       between one and two slots. */
    volatile LONG ReadBatchSlotCount;
    volatile LONG64 ReadBatchGrowTick;
    /* QPC tick of the last read-batch flush any worker sent. One flush finishes
       every pending batch of the target, so letting each idle worker send its
       own only stacks synchronous control commands on the stack thread that has
       to complete the batches. */
    volatile LONG64 ReadFlushTick;
    /* Slots one write worker asks for per small-slot batch. Same AIMD as the
       read side: a flush that comes back with fewer slots than the batch had
       proves the batch is larger than the offered write depth, so it is
       lowered; a full batch with writes still waiting in the driver grows it.
       Buffer capacity is sized for the maximum, so growing never reallocates. */
    volatile LONG WriteBatchSlotCount;
    volatile LONG64 WriteBatchGrowTick;
    volatile LONG64 WriteFlushTick;
    BOOLEAN RegisteredInSession;
    struct AK_DISK* SessionNext;
};

void* AkAllocZero(size_t size);
void AkFree(void* ptr);
AK_STATUS AkFromWin32Error(DWORD error);
