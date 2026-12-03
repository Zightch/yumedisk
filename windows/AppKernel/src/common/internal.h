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
    HANDLE EventWorkerThread;
    AK_DISK_WORKER_CONTEXT EventWorkerContext;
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
    /* 停机闸门：worker 在调用宿主回调（read_bytes / read_source /
       release_read_sources / on_event）前先登记，返回后注销。停 worker 超出
       预算时先关闸，等已经进入的回调返回，之后才把盘交回宿主。宿主因此可以
       在 AkRemoveDisk 返回（即使返回超时）之后释放 disk_ctx，而迟到的 I/O
       完成不会再解引用它。 */
    volatile LONG HostCallbacksActive;
    volatile LONG HostCallbacksBlocked;
    /* 停机预算超时、盘对象被有意保留（泄漏）时置位。之后的 AkDiskRemove
       不能再因为 Lifecycle==Closed 就直接返回成功——否则宿主会以为盘已经
       拆干净并释放 runtime，而滞后的 worker 还会引用它。 */
    volatile LONG Abandoned;
    BOOLEAN RegisteredInSession;
    struct AK_DISK* SessionNext;
};

/* 停机预算：一个盘上所有 worker 退出的总时间上限。worker 自身只对在飞 IO 发
   CancelIoEx，不自行放弃；真正的时间闸门在 join 这一侧。超预算时调用方保留盘
   对象（含 worker 数组/上下文/事件句柄），宁可泄漏也不能让线程回头访问已经
   freed 的内存。 */
#define AK_DISK_STOP_JOIN_BUDGET_MS 5000u

void* AkAllocZero(size_t size);
void AkFree(void* ptr);
AK_STATUS AkFromWin32Error(DWORD error);

/* 与 AkDiskStopWorkers 相同，但返回 FALSE 表示有 worker 没在预算内退出；
   此时本函数不释放 worker 数组、不关闭事件、不置 running 标志，调用方必须
   保留盘对象。AkDiskStopWorkers 保留原签名，内部转调本函数并忽略结果。 */
BOOLEAN AkDiskStopWorkersBounded(
    AK_DISK* disk);

/* 拆盘共用路径：置 AkStateClosed、停 worker、从会话注销、销毁。
   AkDiskRemove 与 AkSessionRemoveAllDisks 都用它，避免两条 teardown 分叉。
   返回 FALSE 表示 worker 未退出、盘对象被保留（仍留在会话链表里，供会话
   关闭时重试）。 */
BOOLEAN AkDiskTeardown(
    AK_DISK* disk,
    AK_STATUS remove_status);

/* 宿主回调闸门。Enter 返回 FALSE 表示停机闸门已关闭，调用方必须跳过宿主
   回调（按失败/不支持处理）。登记成功必须配对调用 Leave。 */
BOOLEAN AkDiskEnterHostCallback(
    AK_DISK* disk);

void AkDiskLeaveHostCallback(
    AK_DISK* disk);

void AkDiskBlockHostCallbacks(
    AK_DISK* disk);

BOOLEAN AkDiskHostCallbacksIdle(
    AK_DISK* disk);
