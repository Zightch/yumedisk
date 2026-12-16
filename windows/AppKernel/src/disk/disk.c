#include "disk/disk.h"

#include "data/read.h"
#include "data/write.h"
#include "data/write_event.h"
#include "event/event.h"

static void AkDiskQueueResponse(
    AK_DISK* disk,
    AK_RESPONSE_TYPE type,
    AK_STATUS status)
{
    AK_RESPONSE response = {0};

    response.Type = type;
    response.DiskHandle = disk->Handle;
    response.ClientToken = disk->Params.ClientToken;
    response.DiskRuntimeId = disk->DiskRuntimeId;
    response.Status = status;
    AkSessionQueueResponse(disk->Session, &response);
}

static AK_STATUS AkDiskValidateName(
    const WCHAR* name)
{
    UINT32 index;

    if (name == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    for (index = 0u; index < YUMEDISK_FRIENDLY_NAME_MAX_CHARS; ++index) {
        if (name[index] == L'\0') {
            return AK_STATUS_SUCCESS;
        }
    }
    return AK_STATUS_INVALID_PARAMETER;
}

static AK_STATUS AkDiskValidateParams(
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops)
{
    BOOLEAN page_delivery;

    if ((params == NULL) || (disk_ops == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->SectorSize == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (params->DiskSizeBytes == 0ull) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (params->PageDelivery > 1u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (AkDiskValidateName(params->FriendlyName) != AK_STATUS_SUCCESS) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    page_delivery = params->PageDelivery != 0u;
    if (disk_ops->on_event == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (page_delivery) {
        /* Page delivery only needs the section and the event callback; the
           slot-engine parameters and callbacks are not used. */
        if (params->MediaSection == 0ull) {
            return AK_STATUS_INVALID_PARAMETER;
        }
        return AK_STATUS_SUCCESS;
    }

    if (params->QueueDepth == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (params->QueueDepth > AK_MAX_QUEUE_DEPTH) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((params->ReadWorkerCount == 0u) ||
        (params->ReadWorkerCount > AK_MAX_WORKERS)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((params->WriteWorkerCount == 0u) ||
        (params->WriteWorkerCount > AK_MAX_WORKERS)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (AkCeilDivU32(params->QueueDepth, params->WriteWorkerCount) > 64u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (params->AckBatchMaxRanges == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((disk_ops->read_bytes == NULL) ||
        (disk_ops->stage_write == NULL) ||
        (disk_ops->write_event_finished == NULL) ||
        (disk_ops->acquire_write_slot_buffer == NULL) ||
        (disk_ops->release_write_slot_buffer == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((disk_ops->read_source == NULL) !=
        (disk_ops->release_read_sources == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((disk_ops->write_target == NULL) !=
        (disk_ops->release_write_targets == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskWaitSet(AK_DISK* disk, AK_DISK_WAIT_STAGE stage, UINT32 workers_total)
{
    AcquireSRWLockExclusive(&disk->WaitLock);
    if (disk->WaitState.Stage != stage) {
        disk->WaitState.Generation += 1u;
        disk->WaitState.StageStartTick = AkTickMs();
        disk->WaitState.Stage = stage;
    }
    disk->WaitState.WorkersTotal = workers_total;
    disk->WaitState.WorkersRemaining = workers_total;
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

static void AkDiskWaitSetWorkers(AK_DISK* disk, UINT32 workers_remaining)
{
    AcquireSRWLockExclusive(&disk->WaitLock);
    disk->WaitState.WorkersRemaining = workers_remaining;
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

static AK_STATUS AkDiskSendCreate(AK_DISK* disk)
{
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status = AkSessionGetTransport(disk->Session, &file, &session_id);
    if (status != AK_STATUS_SUCCESS) return status;
    if (!AkSessionIsRunning(disk->Session)) return AK_STATUS_NOT_FOUND;

    /* CREATE is not idempotent. A failed attempt follows the normal rollback
       path rather than holding LifecycleLock across an unbounded retry. */
    status = AkProtocolCreateDisk(file, session_id, &disk->Params, disk->Handle);
    if (AkAtomicRead(&disk->Session->Lifecycle) == AkStateClosing) {
        return AK_STATUS_DELETE_PENDING;
    }
    if (status != AK_STATUS_SUCCESS) AkDiskRecordCommandFailure(disk, status);
    return status;
}

static AK_STATUS AkDiskSendRemove(AK_DISK* disk)
{
    UINT32 attempt;

    attempt = 0u;
    for (;;) {
        HANDLE file;
        UINT64 session_id;
        AK_STATUS status;

        status = AkSessionGetTransport(disk->Session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            /* The target is unreachable from this session; close/cleanup will
               have removed it. This is a determined outcome, not a retry. */
            return AK_STATUS_SUCCESS;
        }

        AkDiskWaitSet(disk, AkDiskWaitStageRemoveDiskRetry, 0u);
        status = AkProtocolRemoveDisk(file, session_id, disk->Handle, 0u);
        if ((status == AK_STATUS_SUCCESS) || (status == AK_STATUS_NOT_FOUND)) {
            return status;
        }

        AkDiskRecordCommandFailure(disk, status);
        if (!AkStatusIsRetryable(status)) return status;
        /* The close owner has already taken responsibility for all rows. */
        if (!AkSessionIsRunning(disk->Session)) return AK_STATUS_SUCCESS;

        AkControlRetryDelay(++attempt);
    }
}

BOOLEAN AkDiskWaitForWorkerStart(
    AK_DISK* disk,
    HANDLE* file,
    UINT64* session_id)
{
    HANDLE events[] = { disk->StopEvent, disk->StartEvent };
    DWORD wait = WaitForMultipleObjects(2u, events, FALSE, INFINITE);
    AK_STATUS status;

    if (wait == WAIT_FAILED) {
        status = AkStatusFromWin32(GetLastError());
    } else {
        if ((wait == WAIT_OBJECT_0) || (AkAtomicRead(&disk->StopRequested) != 0)) {
            return FALSE;
        }
        status = AkSessionGetTransport(disk->Session, file, session_id);
        if (status == AK_STATUS_SUCCESS) {
            return TRUE;
        }
    }

    AkDiskRecordCommandFailure(disk, status);
    AkDiskSetBroken(disk, status);
    return FALSE;
}

static void AkDiskSignalStop(AK_DISK* disk)
{
    AkAtomicSet(&disk->StopRequested, 1);
    if (disk->StopEvent != NULL) {
        SetEvent(disk->StopEvent);
    }
}

static void AkDiskStopWorkersAndDrain(
    AK_DISK* disk)
{
    UINT32 reads = (disk->ReadWorkers != NULL) ? disk->Params.ReadWorkerCount : 0u;
    UINT32 writes = (disk->WriteWorkers != NULL) ? disk->Params.WriteWorkerCount : 0u;

    AkDiskWaitSet(disk, AkDiskWaitStageStopWorkersJoin, reads + writes);
    if (reads != 0u) {
        AkReadPlaneJoin(disk);
        AkDiskWaitSetWorkers(disk, writes);
    }
    if (writes != 0u) {
        AkWritePlaneJoin(disk);
        AkDiskWaitSetWorkers(disk, 0u);
    }
    AkWriteEventsDiscard(disk);
    AkDiskGateClose(disk);
    AkDiskWaitSet(disk, AkDiskWaitStageHostCallbackDrain, 0u);
    AkDiskGateWaitEmpty(disk);
    AkDiskWaitSet(disk, AkDiskWaitStageTeardown, 0u);
}

static void AkDiskFinishTeardown(AK_DISK* disk, AK_STATUS response_status)
{
    AkSessionRemoveDisk(disk->Session, disk);
    AkHandleRetire(disk->Session->DiskHandles, disk->Handle);

    /* 盘引用仍保留原句柄。等待者在同一把锁下检查 Removing，避免错过完成通知。 */
    AcquireSRWLockExclusive(&disk->WaitLock);
    disk->WaitState.Stage = AkDiskWaitStageIdle;
    disk->WaitState.WorkersRemaining = 0u;
    AkAtomicSet(&disk->Lifecycle, AkStateClosed);
    WakeAllConditionVariable(&disk->TeardownDone);
    ReleaseSRWLockExclusive(&disk->WaitLock);

    AkDiskQueueResponse(disk, AkResponseDiskRemoved, response_status);
}

static void AkDiskTeardown(
    AK_DISK* disk,
    BOOLEAN send_remove,
    const AK_DISK_EVENT* removed_event)
{
    AK_STATUS remove_status;

    AkDiskWaitSet(disk, AkDiskWaitStageTeardown, 0u);
    AkDiskSignalStop(disk);
    remove_status = send_remove ? AkDiskSendRemove(disk) : AK_STATUS_SUCCESS;

    AkDiskStopWorkersAndDrain(disk);
    /* DeviceRemoved is the last use of disk_ctx, after all prior callbacks. */
    if (removed_event == NULL) {
        AkDiskLogWriteProbe(disk);
    } else {
        AkDiskGateEnterMustRun(disk);
        (void)disk->Ops.on_event(disk->DiskCtx, removed_event);
        AkDiskGateLeave(disk);
    }
    AkDiskFinishTeardown(disk, remove_status);
}

AK_STATUS AkDiskRemove(
    AK_DISK* disk)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    session = disk->Session;
    AcquireSRWLockShared(&session->LifecycleLock);
    status = (AkAtomicRead(&session->Lifecycle) == AkStateClosed)
        ? AK_STATUS_NOT_FOUND : AkClaimTeardown(&disk->Lifecycle, AkStateRemoving);
    if (status == AK_STATUS_SUCCESS) {
        AkDiskTeardown(disk, TRUE, NULL);
    }
    ReleaseSRWLockShared(&session->LifecycleLock);
    return status;
}

void AkDiskHandleDeviceRemoved(
    AK_DISK* disk,
    const AK_DISK_EVENT* event_record)
{
    if ((disk == NULL) || (event_record == NULL) ||
        (AkClaimTeardown(&disk->Lifecycle, AkStateRemoving) != AK_STATUS_SUCCESS)) {
        return;
    }

    AkDiskTeardown(disk, FALSE, event_record);
}

void AkDiskTeardownSession(AK_DISK* disk)
{
    /* 会话持有独占生命周期锁，建盘已结束。只有 DeviceRemoved 可能正在拆盘。 */
    if (AkClaimTeardown(&disk->Lifecycle, AkStateRemoving) == AK_STATUS_SUCCESS) {
        AkDiskTeardown(disk, FALSE, NULL);
        return;
    }

    AcquireSRWLockExclusive(&disk->WaitLock);
    while (AkAtomicRead(&disk->Lifecycle) == AkStateRemoving) {
        (void)SleepConditionVariableSRW(&disk->TeardownDone, &disk->WaitLock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status)
{
    LONG previous;

    if (disk == NULL) {
        return;
    }

    previous = AkAtomicCas(&disk->Lifecycle, AkStateBroken, AkStateRunning);
    if (previous == AkStateRunning) {
        AkAtomicSet(&disk->LastError, status);
    }
}

void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    if (disk == NULL) {
        return;
    }

    AkSessionRecordCommandFailure(disk->Session, status);
    AkAtomicSet(&disk->LastError, status);
}

void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    if (disk == NULL) {
        return;
    }

    AkSessionRecordProtocolFailure(disk->Session, status);
    AkAtomicSet(&disk->LastError, status);
}

static void AkDiskDestroy(AK_OBJECT_HEADER* object)
{
    AK_DISK* disk = (AK_DISK*)object;
    AK_SESSION* session = disk->Session;

    AkFree(disk->WriteWorkers);
    AkCloseOwnedHandle(disk->WriteDrainDone);
    AkCloseOwnedHandle(disk->WriteDrainEvent);
    AkCloseOwnedHandle(disk->StartEvent);
    AkCloseOwnedHandle(disk->StopEvent);
    AkFree(disk);
    AkObjectRelease(&session->Header);
}

static BOOLEAN AkDiskCreateEvents(AK_DISK* disk)
{
    disk->StopEvent = AkCreateManualEvent();
    disk->StartEvent = AkCreateManualEvent();
    disk->WriteDrainEvent = AkCreateManualEvent();
    disk->WriteDrainDone = AkCreateManualEvent();
    return (disk->StopEvent != NULL) && (disk->StartEvent != NULL) &&
        (disk->WriteDrainEvent != NULL) && (disk->WriteDrainDone != NULL);
}

static AK_DISK* AkDiskAllocate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx)
{
    AK_DISK* disk;

    disk = (AK_DISK*)AkAllocZero(sizeof(*disk));
    if (disk == NULL) {
        return NULL;
    }

    disk->Header.RefCount = 1;
    disk->Header.OnLastRelease = AkDiskDestroy;
    disk->Params = *params;
    disk->Ops = *disk_ops;
    disk->DiskCtx = disk_ctx;
    disk->DiskRuntimeId = AkSessionNextTxId(session);
    disk->Lifecycle = AkStateStarting;
    InitializeConditionVariable(&disk->TeardownDone);
    InitializeSRWLock(&disk->WriteEventLock);
    InitializeSRWLock(&disk->WaitLock);
    InitializeSRWLock(&disk->PublishLock);
    AkDiskGateInitialize(disk);

    AkObjectAddRef(&session->Header);
    disk->Session = session;
    if (!params->PageDelivery && !AkDiskCreateEvents(disk)) {
        AkObjectRelease(&disk->Header);
        return NULL;
    }
    return disk;
}

static void AkDiskPublish(AK_DISK* disk, AK_DISK_HANDLE* out_disk)
{
    AcquireSRWLockExclusive(&disk->PublishLock);
    AkAtomicSet(&disk->Lifecycle, AkStateRunning);
    if (disk->StartEvent != NULL) {
        SetEvent(disk->StartEvent);
    }
    *out_disk = disk->Handle;
    AkDiskQueueResponse(disk, AkResponseDiskOnline, AK_STATUS_SUCCESS);
    AkEventDeliverPendingLocked(disk);
    ReleaseSRWLockExclusive(&disk->PublishLock);
}

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK_HANDLE* out_disk)
{
    AK_DISK* disk;
    AK_STATUS status;

    if (out_disk != NULL) {
        *out_disk = 0u;
    }
    if ((session == NULL) || (params == NULL) || (disk_ops == NULL) ||
        (session->DiskHandles == NULL) || (out_disk == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskValidateParams(params, disk_ops);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    disk = AkDiskAllocate(session, params, disk_ops, disk_ctx);
    if (disk == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* The handle is the disk identity, so it exists before the disk becomes
       visible in the session list: a query never sees Handle == 0. */
    status = AkHandleAllocate(session->DiskHandles, &disk->Header, &disk->Handle);
    if (status != AK_STATUS_SUCCESS) {
        goto release_disk;
    }

    status = AkSessionRegisterDisk(session, disk);
    if (status != AK_STATUS_SUCCESS) {
        goto retire_handle;
    }

    if (!params->PageDelivery) {
        status = AkReadPlaneStart(disk);
        if (status == AK_STATUS_SUCCESS) {
            status = AkWritePlaneStart(disk);
        }
        if (status != AK_STATUS_SUCCESS) {
            goto rollback;
        }
    }

    status = AkDiskSendCreate(disk);
    if (status != AK_STATUS_SUCCESS) {
        goto rollback;
    }

    if (!AkSessionIsRunning(session)) {
        status = AK_STATUS_DELETE_PENDING;
        goto rollback;
    }
    AkDiskPublish(disk, out_disk);
    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;

rollback:
    AkDiskSignalStop(disk);
    AkDiskStopWorkersAndDrain(disk);
    /* 回滚从未发布，已取得盘引用的事件线程也不能再缓存或交付事件。 */
    AcquireSRWLockExclusive(&disk->PublishLock);
    AkAtomicSet(&disk->Lifecycle, AkStateClosed);
    ReleaseSRWLockExclusive(&disk->PublishLock);
    AkSessionRemoveDisk(session, disk);
retire_handle:
    AkHandleRetire(session->DiskHandles, disk->Handle);
release_disk:
    AkObjectRelease(&disk->Header);
    return status;
}
