#include "disk/ak_disk.h"

#include "disk/internal.h"
#include "disk/read/batch/batch.h"
#include "disk/state/state.h"
#include "disk/worker/worker.h"
#include "disk/write/ack/ack.h"
#include "disk/write/slot/slot.h"
#include "disk/write/track/track.h"

static AK_STATUS AkDiskPrimeReadAvailability(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->PrimedReadSlotDepth = disk->Params.QueueDepth;
    ReleaseSRWLockExclusive(&disk->Lock);
    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroy(
    AK_DISK* disk)
{
    AK_WRITE_EVENT_RECORD* active_events;
    AK_WRITE_EVENT_RECORD* finalized_events;

    if (disk == NULL) {
        return;
    }

    if (disk->RegisteredInSession && (disk->Session != NULL)) {
        AkSessionUnregisterDisk(disk->Session, disk);
    }

    AkDiskStopWorkers(disk);
    AkDiskClearPendingWriteAcks(disk);

    AcquireSRWLockExclusive(&disk->WriteTrackLock);
    active_events = disk->ActiveWriteEvents;
    finalized_events = disk->FinalizedWriteEventsHead;
    disk->ActiveWriteEvents = NULL;
    disk->FinalizedWriteEventsHead = NULL;
    disk->FinalizedWriteEventsTail = NULL;
    disk->FinalizedWriteEventCount = 0u;
    ReleaseSRWLockExclusive(&disk->WriteTrackLock);

    AkDiskFreeWriteEventList(active_events);
    AkDiskFreeWriteEventList(finalized_events);

    if (disk->StopEvent != NULL) {
        CloseHandle(disk->StopEvent);
        disk->StopEvent = NULL;
    }
    AkFree(disk);
}

void AkDiskDestroyDetached(
    AK_DISK* disk)
{
    AkDiskDestroy(disk);
}

static AK_STATUS AkDiskEmitLifecycleEvent(
    AK_DISK* disk,
    AK_RESPONSE_TYPE type,
    AK_STATUS status)
{
    AK_RESPONSE response_record;

    (void)memset(&response_record, 0, sizeof(response_record));
    response_record.Type = type;
    response_record.TargetId = disk->State.TargetId;
    response_record.DiskRuntimeId = disk->State.DiskRuntimeId;
    response_record.Status = status;
    return AkResponseQueuePush(disk->Session, &response_record);
}

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk)
{
    AK_DISK* disk;
    HANDLE control_file;
    UINT64 session_id;
    UINT64 runtime_id;
    AK_STATUS status;

    if (out_disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_disk = NULL;

    status = AkDiskValidateParams(params, disk_ops);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    disk = (AK_DISK*)AkAllocZero(sizeof(*disk));
    if (disk == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->Session = session;
    disk->Params = *params;
    /* 起步批大小按常见 offered depth 取小值；worker 分配缓冲的上限仍是
       AkDiskInitialReadBatchSlots（QueueDepth 允许的满批），AIMD 只能在这个
       上限内回升（见 AkDiskGrowReadBatchSlots）。 */
    disk->ReadBatchSlotCount = AkDiskInitialReadBatchActiveSlots(params);
    disk->WriteBatchSlotCount = AkDiskInitialWriteBatchActiveSlots(params);
    disk->DiskOps = *disk_ops;
    disk->DiskCtx = disk_ctx;
    InitializeSRWLock(&disk->Lock);
    InitializeSRWLock(&disk->WriteAckLock);
    InitializeSRWLock(&disk->WriteTrackLock);
    AkDiskInitializeState(disk);

    disk->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (disk->StopEvent == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkDiskDestroy(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateStarting;
    ReleaseSRWLockExclusive(&disk->Lock);

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkSessionRegisterDisk(session, disk, &runtime_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskDestroy(disk);
        return status;
    }

    (void)runtime_id;

    status = AkDiskStartWorkers(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskPrimeReadAvailability(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkProtocolCreateDisk(control_file, session_id, &disk->Params);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskStartEventWorker(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateRunning;
    disk->State.LastError = AK_STATUS_SUCCESS;
    ReleaseSRWLockExclusive(&disk->Lock);

    status = AkDiskEmitLifecycleEvent(disk, AkResponseDiskOnline, AK_STATUS_SUCCESS);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AcquireSRWLockExclusive(&disk->Lock);
        disk->State.Lifecycle = AkStateBroken;
        ReleaseSRWLockExclusive(&disk->Lock);
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    *out_disk = disk;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskRemove(AK_DISK* disk)
{
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_STATUS remove_status;
    BOOLEAN already_closed;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    already_closed = (BOOLEAN)((disk->State.Lifecycle == AkStateClosed) ||
                               (disk->State.Lifecycle == AkStateRemoving));
    if (!already_closed) {
        disk->State.Lifecycle = AkStateRemoving;
        disk->State.LastError = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    if (already_closed) {
        return AK_STATUS_SUCCESS;
    }

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        control_file = NULL;
        session_id = 0ull;
    }

    AkDiskSignalWorkerStop(disk);

    remove_status = AK_STATUS_SUCCESS;
    if ((control_file != NULL) && (control_file != INVALID_HANDLE_VALUE) && (session_id != 0ull)) {
        remove_status = AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
    }

    AkDiskStopWorkers(disk);

    if (remove_status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, remove_status);
    }

    status = AkDiskEmitLifecycleEvent(disk, AkResponseDiskRemoved, remove_status);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&disk->Lock);

    AkSessionUnregisterDisk(disk->Session, disk);
    AkDiskDestroy(disk);
    return remove_status;
}

AK_STATUS AkDiskDetach(AK_DISK* disk)
{
    BOOLEAN already_closed;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    already_closed = (BOOLEAN)(disk->State.Lifecycle == AkStateClosed);
    if (!already_closed) {
        disk->State.Lifecycle = AkStateRemoving;
        disk->State.LastError = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    if (already_closed) {
        return AK_STATUS_SUCCESS;
    }

    AkDiskSignalWorkerStop(disk);
    AkDiskStopWorkers(disk);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&disk->Lock);

    AkSessionUnregisterDisk(disk->Session, disk);
    AkDiskDestroy(disk);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskNotifyDataChanged(
    AK_DISK* disk)
{
    AK_SESSION* session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS status;

    status = AkDiskPrepareNotifyDataChanged(disk, &session, &target_id);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        return status;
    }

    status = AkProtocolNotifyDataChanged(control_file, session_id, target_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        return status;
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskReportStagingAdopted(
    AK_DISK* disk,
    LONG status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt)
{
    AK_SESSION* session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS command_status;

    command_status = AkDiskPrepareNotifyDataChanged(disk, &session, &target_id);
    if (command_status != AK_STATUS_SUCCESS) {
        return command_status;
    }

    command_status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, command_status);
        return command_status;
    }

    command_status = AkProtocolAdoptStagingAck(
        control_file,
        session_id,
        target_id,
        status,
        adopted_count,
        remaining_count,
        attempt);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, command_status);
        return command_status;
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskQueryState(
    AK_DISK* disk,
    AK_DISK_STATE* out_state)
{
    if ((disk == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&disk->Lock);
    *out_state = disk->State;
    ReleaseSRWLockShared(&disk->Lock);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskQueryStats(
    AK_DISK* disk,
    AK_DISK_STATS* out_stats)
{
    if ((disk == NULL) || (out_stats == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&disk->Lock);
    *out_stats = disk->Stats;
    ReleaseSRWLockShared(&disk->Lock);
    return AK_STATUS_SUCCESS;
}
