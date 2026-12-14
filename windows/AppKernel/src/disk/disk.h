#pragma once

#include "session/session.h"

typedef struct AK_READ_WORKER AK_READ_WORKER;
typedef struct AK_WRITE_WORKER AK_WRITE_WORKER;
typedef struct AK_WRITE_EVENT AK_WRITE_EVENT;

/* 建盘事务里最多缓存两条盘级事件：KMDF 会话对每个盘行只保留一条
   DeviceRemoved 和一条 StopRequest（新的弹出 attempt 替换旧的未交付记录，
   见 session.c 的 ControlSessionCacheEventLocked）。槽位顺序就是交付顺序：
   StopRequest 在 DeviceRemoved 之前，与驱动 ControlSessionTakeEntryLocked
   的发布顺序一致。 */
#define AK_DISK_PENDING_EVENT_MAX 2u

typedef enum AK_DISK_PENDING_EVENT_SLOT {
    AkDiskPendingStopRequest = 0,
    AkDiskPendingDeviceRemoved = 1
} AK_DISK_PENDING_EVENT_SLOT;

typedef enum AK_DISK_PUBLISH_STATE {
    AkDiskPublishStarting = 0,
    AkDiskPublishPublished = 1,
    AkDiskPublishFailed = 2
} AK_DISK_PUBLISH_STATE;

typedef struct AK_DISK {
    AK_OBJECT_HEADER Header;
    AK_DISK_HANDLE Handle;
    UINT32 ClientToken;
    AK_SESSION* Session;
    AK_DISK_PARAMS Params;
    AK_DISK_OPS Ops;
    void* DiskCtx;
    UINT64 DiskRuntimeId;
    BOOLEAN PageDelivery;

    volatile LONG Lifecycle;
    volatile LONG StopRequested;
    SRWLOCK StateLock;
    HANDLE StopEvent;
    HANDLE StartEvent;
    HANDLE TeardownDone;

    /* 建盘发布锁：置 Running、写 *out_disk、入队 DiskOnline 与交付 Starting
       期间缓存的事件在同一个临界区。事件线程拿同一把锁决定缓存还是直接
       交付，所以句柄写入前不会交付，写入后到达的事件也不会漏掉。 */
    SRWLOCK PublishLock;
    AK_DISK_PUBLISH_STATE PublishState;
    YUMEDISK_DISK_EVENT PendingEvents[AK_DISK_PENDING_EVENT_MAX];
    BOOLEAN PendingEventValid[AK_DISK_PENDING_EVENT_MAX];

    /* Host callback gate. Enter/leave are counted; the gate closes before
       teardown waits for every already-entered callback. Must-run callbacks
       (slot buffer and lease returns) ignore the closed flag. */
    SRWLOCK GateLock;
    CONDITION_VARIABLE GateCond;
    volatile LONG GateClosed;
    volatile LONG ActiveCallbacks;

    AK_READ_WORKER* ReadWorkers;
    UINT32 ReadWorkerCount;
    AK_WRITE_WORKER* WriteWorkers;
    UINT32 WriteWorkerCount;
    volatile LONG ReadPlaneStarted;
    volatile LONG WritePlaneStarted;
    /* 写 worker 数组在线程 join 之后仍保留到盘对象释放：StopRequest 的结果栅栏
       可能与其他拆除路径并发读它。 */
    volatile LONG WritePlaneJoined;

    volatile LONG ReadBatchCapacity;
    volatile LONG ReadBatchActive;
    volatile LONG WriteBatchCapacity;
    volatile LONG WriteBatchActive;
    volatile LONG64 ReadFlushTick;
    volatile LONG64 WriteFlushTick;
    volatile LONG64 ReadGrowTick;
    volatile LONG64 WriteGrowTick;

    AK_DISK_STATS Stats;
    AK_STATUS LastError;

    /* 写事件在 staging 期间的记录。终态只由驱动的 closed 给出：记录只用来
       拒绝已失败事件的后续分片，并承载 closed 之前的 staging（既不能提交也
       不能丢弃）。 */
    SRWLOCK WriteEventLock;
    AK_WRITE_EVENT* WriteEvents;

    /* StopRequest 交给上层之前的顺序栅栏：先让写 worker 处理完已经完成、可能
       带 closed 的批结果，再回调 on_event。事件线程发代次并等每个 worker 在
       一轮结果处理之后应答。 */
    HANDLE WriteDrainEvent;
    HANDLE WriteDrainDone;
    volatile LONG WriteDrainGeneration;

    /* Optional write-batch probes (YUMEDISK_AK_PROBE=1). Off by default:
       every update is behind one predictable branch on the global flag. */
    volatile LONG64 WriteProbeCompletions;
    volatile LONG64 WriteProbeFilled;
    volatile LONG64 WriteProbePosted;
    volatile LONG64 WriteProbePostedHist[4];
    volatile LONG64 WriteProbeFilledHist[4];
    volatile LONG64 WriteProbeGrow;
    volatile LONG64 WriteProbeShrink;
    volatile LONG64 WriteProbeActive;
    volatile LONG64 WriteProbeActiveMax;

    SRWLOCK WaitLock;
    AK_DISK_WAIT_STATE WaitState;
} AK_DISK;

AK_STATUS AkDiskValidateParams(
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops);

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_HANDLE_TABLE* handle_table,
    AK_DISK_HANDLE* out_disk);

void AkDiskDestroy(
    AK_OBJECT_HEADER* object);

AK_STATUS AkDiskRemove(
    AK_DISK* disk);

void AkDiskHandleDeviceRemoved(
    AK_DISK* disk,
    const AK_DISK_EVENT* event_record);

void AkDiskTeardownSession(
    AK_SESSION* session,
    AK_DISK* disk);

void AkDiskSignalStop(
    AK_DISK* disk);

void AkDiskRetireHandle(
    AK_DISK* disk);

AK_SESSION* AkDiskAcquireSession(
    AK_DISK* disk);

void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordReadSlotPost(
    AK_DISK* disk);

void AkDiskRecordReadSlotCompletion(
    AK_DISK* disk);

void AkDiskRecordWriteSlotPost(
    AK_DISK* disk);

void AkDiskRecordWriteSlotCompletion(
    AK_DISK* disk);

void AkDiskLogWriteProbe(
    AK_DISK* disk);

void AkDiskQueueResponse(
    AK_DISK* disk,
    AK_RESPONSE_TYPE type,
    UINT64 event_id,
    UINT32 total_seq,
    UINT32 flags,
    AK_STATUS status);

/* Gate */
void AkDiskGateInitialize(
    AK_DISK* disk);

BOOLEAN AkDiskGateEnter(
    AK_DISK* disk);

BOOLEAN AkDiskGateEnterMustRun(
    AK_DISK* disk);

void AkDiskGateLeave(
    AK_DISK* disk);

void AkDiskGateClose(
    AK_DISK* disk);

void AkDiskGateWaitEmpty(
    AK_DISK* disk);

UINT32 AkDiskGateActive(
    AK_DISK* disk);

/* Wait-state diagnostics */
void AkDiskWaitSet(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage,
    UINT32 workers_total);

void AkDiskWaitSetWorkers(
    AK_DISK* disk,
    UINT32 workers_remaining);

void AkDiskWaitClear(
    AK_DISK* disk);

/* Data planes */
AK_STATUS AkDiskStartReadPlane(
    AK_DISK* disk);

AK_STATUS AkDiskStartWritePlane(
    AK_DISK* disk);

void AkDiskJoinReadPlane(
    AK_DISK* disk);

void AkDiskJoinWritePlane(
    AK_DISK* disk);

/* Write-event termination */
void AkWriteEventsFinishAll(
    AK_DISK* disk,
    AK_STATUS status);

/* 把已经完成、可能带 closed 的写批结果处理完再返回。StopRequest 交给上层之前
   调用：驱动的 close 已送进结果缓冲，等价于这些事件的 staging 已经收口。 */
void AkDiskWritePlaneDrainCompleted(
    AK_DISK* disk);

void AkWriteEventsDestroy(
    AK_DISK* disk);
