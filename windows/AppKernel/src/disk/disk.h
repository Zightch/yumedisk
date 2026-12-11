#pragma once

#include "session/session.h"

typedef struct AK_READ_WORKER AK_READ_WORKER;
typedef struct AK_WRITE_WORKER AK_WRITE_WORKER;
typedef struct AK_WRITE_TRACK AK_WRITE_TRACK;

/* One entry in the finalized-write ring. The ring keeps the last
   QueueDepth finalized events in finalization order; the next finalization
   overwrites the oldest slot. No timestamps, no sorting, no allocation. */
typedef struct AK_FINALIZED_WRITE {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 Failed;
    AK_STATUS FinalStatus;
} AK_FINALIZED_WRITE;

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

    SRWLOCK StagingLock;
    AK_WRITE_TRACK* WriteTracks;
    AK_FINALIZED_WRITE* FinalizedWrites;
    UINT32 FinalizedWriteCapacity;
    UINT32 FinalizedWriteHead;
    volatile LONG FinalizedWriteCount;
    volatile LONG64 StagingFragments;
    volatile LONG PendingStopAttempt;
    volatile LONG LastTakeTaken;
    volatile LONG LastTakeRemaining;
    volatile LONG TakeCalled;

    /* Optional probes (YUMEDISK_AK_PROBE=1). Off by default: every update is
       behind one predictable branch on the global enable flag. */
    volatile LONG64 StagingProbeAcquires;
    volatile LONG64 StagingProbeWaitTicks;
    volatile LONG64 StagingProbeHoldTicks;
    volatile LONG64 StagingProbeTrackAllocs;
    volatile LONG64 StagingProbeTrackFrees;
    volatile LONG64 StagingProbeFinals;
    volatile LONG64 StagingProbePushes;
    volatile LONG64 StagingProbePushTicks;
    volatile LONG64 StagingProbeWriteCompletions;
    volatile LONG64 StagingProbeWriteFilled;
    volatile LONG64 StagingProbeWritePosted;
    volatile LONG64 StagingProbePostedHist[4];
    volatile LONG64 StagingProbeFilledHist[4];
    volatile LONG64 StagingProbeWriteGrow;
    volatile LONG64 StagingProbeWriteShrink;
    volatile LONG64 StagingProbeWriteActive;
    volatile LONG64 StagingProbeWriteActiveMax;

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

void AkDiskHandleTargetRemoved(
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

void AkDiskRecordFinalWrite(
    AK_DISK* disk,
    BOOLEAN committed);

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

/* Staging */
AK_STATUS AkDiskStagingCheckFragment(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 seq,
    UINT32 total_seq);

AK_STATUS AkDiskStagingTrackFragment(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 seq,
    UINT32 total_seq,
    BOOLEAN staged,
    AK_STATUS fragment_status);

void AkDiskStagingTake(
    AK_DISK* disk,
    AK_STAGING_TAKE* out_take);

/* Finalize an event as rejected without requiring a track allocation. Used
   when check/track fails before the event can be recorded (for example
   INSUFFICIENT_RESOURCES): the host still needs one WriteFinalRejected so it
   can drop any staged fragments for this EventId. total_seq == 0 means "fail
   by id": only an active track is finalized; with none, nothing is emitted. */
void AkDiskStagingFailEvent(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS status);

void AkDiskStagingLogProbe(
    AK_DISK* disk);

void AkDiskStagingDestroy(
    AK_DISK* disk);
