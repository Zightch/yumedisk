#pragma once

#include "session/session.h"

typedef struct AK_READ_WORKER AK_READ_WORKER;
typedef struct AK_WRITE_WORKER AK_WRITE_WORKER;
typedef struct AK_WRITE_EVENT AK_WRITE_EVENT;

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
    volatile LONG TeardownStarted;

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

    volatile LONG ReadBatchCapacity;
    volatile LONG ReadBatchActive;
    volatile LONG WriteBatchCapacity;
    volatile LONG WriteBatchActive;
    volatile LONG64 ReadFlushTick;
    volatile LONG64 WriteFlushTick;
    volatile LONG64 ReadGrowTick;
    volatile LONG64 WriteGrowTick;

    SRWLOCK StatsLock;
    AK_DISK_STATS Stats;
    AK_STATUS LastError;

    /* Write-event ack tracking: the only reason AppKernel keeps a per-event
       sequence bitmap is to know when to call write_event_finished once.
       EventIds are monotonic per disk, so HighWater identifies a fragment for
       an already confirmed event (protocol error, never staged again).
       Sticky is set when the layer cannot allocate its own records: from then
       on no fragment is staged and remove/close settles what exists. */
    SRWLOCK WriteEventLock;
    AK_WRITE_EVENT* WriteEvents;
    UINT64 WriteEventHighWater;
    volatile LONG WriteEventSticky;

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

void AkWriteEventsDestroy(
    AK_DISK* disk);
