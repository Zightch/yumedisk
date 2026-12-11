#include "disk/disk.h"

#include "data/read.h"
#include "data/write.h"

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

AK_STATUS AkDiskValidateParams(
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops)
{
    BOOLEAN page_delivery;

    if ((params == NULL) || (disk_ops == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->TargetId > YUMEDISK_USABLE_TARGET_COUNT) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (params->SectorSize == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((params->DiskSizeBytes == 0ull) ||
        ((params->DiskSizeBytes % params->SectorSize) != 0ull)) {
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
    if (params->WriteSlotBytes == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((params->ReadSplitBytes != 0u) &&
        ((params->ReadSplitBytes < params->SectorSize) ||
         ((params->ReadSplitBytes % params->SectorSize) != 0u))) {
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

static AK_STATUS AkDiskResolveAndRegister(
    AK_SESSION* session,
    AK_DISK* disk)
{
    AK_STATUS status;
    UINT32 index;
    UINT32 target;

    status = AK_STATUS_SUCCESS;
    AcquireSRWLockExclusive(&session->DisksLock);

    if (session->DiskCount >= AK_MAX_DISKS) {
        ReleaseSRWLockExclusive(&session->DisksLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    target = disk->Params.TargetId;
    if (target == YUMEDISK_USABLE_TARGET_COUNT) {
        BOOLEAN used[YUMEDISK_USABLE_TARGET_COUNT];
        UINT32 candidate;

        (void)memset(used, 0, sizeof(used));
        for (index = 0u; index < session->DiskCount; ++index) {
            UINT32 existing;

            existing = session->Disks[index]->Params.TargetId;
            if (existing < YUMEDISK_USABLE_TARGET_COUNT) {
                used[existing] = TRUE;
            }
        }

        target = YUMEDISK_USABLE_TARGET_COUNT;
        for (candidate = 0u; candidate < YUMEDISK_USABLE_TARGET_COUNT; ++candidate) {
            if (!used[candidate]) {
                target = candidate;
                break;
            }
        }
        if (target == YUMEDISK_USABLE_TARGET_COUNT) {
            ReleaseSRWLockExclusive(&session->DisksLock);
            return AK_STATUS_ALREADY_EXISTS;
        }
        disk->Params.TargetId = target;
    } else {
        for (index = 0u; index < session->DiskCount; ++index) {
            if (session->Disks[index]->Params.TargetId == target) {
                ReleaseSRWLockExclusive(&session->DisksLock);
                return AK_STATUS_ALREADY_EXISTS;
            }
        }
    }

    session->Disks[session->DiskCount] = disk;
    session->DiskCount += 1u;
    ReleaseSRWLockExclusive(&session->DisksLock);
    return status;
}

AK_SESSION* AkDiskAcquireSession(
    AK_DISK* disk)
{
    AK_SESSION* session;

    session = NULL;
    AcquireSRWLockShared(&disk->StateLock);
    if (disk->Session != NULL) {
        session = disk->Session;
        AkObjectAddRef(&session->Header);
    }
    ReleaseSRWLockShared(&disk->StateLock);
    return session;
}

static void AkDiskStoreLastError(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->StateLock);
    disk->LastError = status;
    ReleaseSRWLockExclusive(&disk->StateLock);
}

static AK_STATUS AkDiskSendCreate(AK_DISK* disk)
{    UINT32 attempt;

    attempt = 0u;
    for (;;) {
        HANDLE file;
        UINT64 session_id;
        AK_STATUS status;

        status = AkSessionGetTransport(disk->Session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }
        if (!AkSessionIsRunning(disk->Session)) {
            return AK_STATUS_NOT_FOUND;
        }

        status = AkProtocolCreateDisk(file, session_id, &disk->Params);
        if (status == AK_STATUS_SUCCESS) {
            return AK_STATUS_SUCCESS;
        }

        AkDiskRecordCommandFailure(disk, status);
        if ((status == AK_STATUS_DELETE_PENDING) ||
            AkStatusIsParameterError(status) ||
            !AkStatusIsRetryable(status)) {
            return status;
        }

        attempt += 1u;
        AkDelayMs(AK_CONTROL_RETRY_DELAY_MS *
            ((attempt > 10u) ? 10u : attempt));
    }
}

static AK_STATUS AkDiskSendRemove(AK_DISK* disk, AK_STATUS* out_status)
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
            *out_status = AK_STATUS_SUCCESS;
            return AK_STATUS_SUCCESS;
        }

        AkDiskWaitSet(disk, AkDiskWaitStageRemoveDiskRetry, 0u);
        status = AkProtocolRemoveDisk(file, session_id, disk->Params.TargetId, 0u);
        if ((status == AK_STATUS_SUCCESS) || (status == AK_STATUS_NOT_FOUND)) {
            *out_status = status;
            return AK_STATUS_SUCCESS;
        }

        AkDiskRecordCommandFailure(disk, status);
        if ((status == AK_STATUS_DELETE_PENDING) &&
            (AkAtomicRead(&disk->Session->Lifecycle) != AkStateRunning)) {
            *out_status = AK_STATUS_SUCCESS;
            return AK_STATUS_SUCCESS;
        }
        if (AkStatusIsParameterError(status) || !AkStatusIsRetryable(status)) {
            *out_status = status;
            return AK_STATUS_SUCCESS;
        }

        attempt += 1u;
        AkDelayMs(AK_CONTROL_RETRY_DELAY_MS *
            ((attempt > 10u) ? 10u : attempt));
    }
}

void AkDiskSignalStop(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    AkAtomicSet(&disk->StopRequested, 1);
    if (disk->StopEvent != NULL) {
        SetEvent(disk->StopEvent);
    }
    if (disk->StartEvent != NULL) {
        SetEvent(disk->StartEvent);
    }
}

void AkDiskRetireHandle(
    AK_DISK* disk)
{
    AK_SESSION* session;
    UINT32 handle;

    if (disk == NULL) {
        return;
    }

    session = AkDiskAcquireSession(disk);
    if ((session == NULL) || (session->HandleTable == NULL)) {
        if (session != NULL) {
            AkObjectRelease(&session->Header);
        }
        return;
    }

    handle = (UINT32)InterlockedExchange(
        (volatile LONG*)&disk->Handle,
        0);
    if (handle != 0u) {
        AkHandleRetire(
            session->HandleTable,
            handle,
            AkObjectTypeDisk);
    }
    AkObjectRelease(&session->Header);
}

static void AkDiskStopWorkersAndDrain(
    AK_DISK* disk)
{
    UINT32 read_workers;
    UINT32 write_workers;
    UINT32 workers_total;
    UINT32 workers_remaining;

    read_workers = disk->PageDelivery ? 0u : disk->ReadWorkerCount;
    write_workers = disk->PageDelivery ? 0u : disk->WriteWorkerCount;

    AkDiskSignalStop(disk);

    workers_total = read_workers + write_workers;
    workers_remaining = workers_total;
    AkDiskWaitSet(
        disk,
        AkDiskWaitStageStopWorkersJoin,
        workers_total);

    if ((AkAtomicRead(&disk->ReadPlaneStarted) != 0) ||
        (disk->ReadWorkers != NULL)) {
        AkDiskJoinReadPlane(disk);
        workers_remaining = (workers_remaining >= read_workers)
            ? (workers_remaining - read_workers)
            : 0u;
        AkDiskWaitSetWorkers(disk, workers_remaining);
    }

    if ((AkAtomicRead(&disk->WritePlaneStarted) != 0) ||
        (disk->WriteWorkers != NULL)) {
        AkDiskJoinWritePlane(disk);
        workers_remaining = (workers_remaining >= write_workers)
            ? (workers_remaining - write_workers)
            : 0u;
        AkDiskWaitSetWorkers(disk, workers_remaining);
    }

    AkDiskGateClose(disk);
    AkDiskWaitSet(disk, AkDiskWaitStageHostCallbackDrain, 0u);
    AkDiskGateWaitEmpty(disk);
    AkDiskWaitSet(disk, AkDiskWaitStageTeardown, 0u);
}

static void AkDiskFinishTeardown(
    AK_DISK* disk,
    AK_SESSION* session,
    AK_STATUS response_status)
{
    if (session != NULL) {
        AkSessionRemoveDisk(session, disk);
    }

    if ((disk->Handle != 0u) && (session != NULL)) {
        AkDiskRetireHandle(disk);
    }

    (void)AkAtomicCas(&disk->Lifecycle, AkStateClosed, AkStateRemoving);
    SetEvent(disk->TeardownDone);

    if (session != NULL) {
        AkDiskQueueResponse(
            disk,
            AkResponseDiskRemoved,
            0ull,
            0u,
            0u,
            response_status);
    }

    AkDiskWaitClear(disk);
}

static void AkDiskTeardown(
    AK_DISK* disk,
    BOOLEAN send_remove,
    AK_STATUS response_status)
{
    AK_SESSION* session;
    AK_STATUS remove_status;

    if (disk == NULL) {
        return;
    }

    session = disk->Session;
    remove_status = response_status;
    AkDiskWaitSet(disk, AkDiskWaitStageTeardown, 0u);
    AkDiskSignalStop(disk);

    if (send_remove && (session != NULL)) {
        (void)AkDiskSendRemove(disk, &remove_status);
    }

    AkDiskStopWorkersAndDrain(disk);
    AkDiskStagingLogProbe(disk);
    AkDiskFinishTeardown(disk, session, remove_status);
}

AK_STATUS AkDiskRemove(
    AK_DISK* disk)
{
    AK_SESSION* session;
    LONG state;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    session = AkDiskAcquireSession(disk);
    if (session == NULL) {
        return AK_STATUS_NOT_FOUND;
    }

    AcquireSRWLockShared(&session->LifecycleLock);
    if (AkAtomicRead(&session->Lifecycle) == AkStateClosed) {
        ReleaseSRWLockShared(&session->LifecycleLock);
        AkObjectRelease(&session->Header);
        return AK_STATUS_NOT_FOUND;
    }

    state = AkAtomicRead(&disk->Lifecycle);
    for (;;) {
        if ((state == AkStateRemoving) || (state == AkStateClosed)) {
            ReleaseSRWLockShared(&session->LifecycleLock);
            AkObjectRelease(&session->Header);
            return (state == AkStateRemoving)
                ? AK_STATUS_DEVICE_BUSY
                : AK_STATUS_NOT_FOUND;
        }
        if ((state != AkStateRunning) && (state != AkStateBroken)) {
            ReleaseSRWLockShared(&session->LifecycleLock);
            AkObjectRelease(&session->Header);
            return AK_STATUS_DEVICE_BUSY;
        }
        if (AkAtomicCas(&disk->Lifecycle, AkStateRemoving, state) == state) {
            break;
        }
        state = AkAtomicRead(&disk->Lifecycle);
    }

    AkDiskTeardown(disk, TRUE, AK_STATUS_SUCCESS);
    ReleaseSRWLockShared(&session->LifecycleLock);
    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;
}

void AkDiskHandleTargetRemoved(
    AK_DISK* disk,
    const AK_DISK_EVENT* event_record)
{
    AK_SESSION* session;
    LONG state;

    if ((disk == NULL) || (event_record == NULL)) {
        return;
    }

    state = AkAtomicRead(&disk->Lifecycle);
    for (;;) {
        if ((state == AkStateRemoving) || (state == AkStateClosed)) {
            return;
        }
        if ((state != AkStateRunning) && (state != AkStateBroken)) {
            return;
        }
        if (AkAtomicCas(&disk->Lifecycle, AkStateRemoving, state) == state) {
            break;
        }
        state = AkAtomicRead(&disk->Lifecycle);
    }

    session = disk->Session;
    AkDiskWaitSet(disk, AkDiskWaitStageTeardown, 0u);
    AkDiskSignalStop(disk);

    /* Stop the data plane and drain every callback it already entered before
       handing the TargetRemoved callback to the host. The callback is the last
       use of disk_ctx: after it returns, only local teardown work remains. */
    AkDiskStopWorkersAndDrain(disk);
    if ((disk->Ops.on_event != NULL) && AkDiskGateEnterMustRun(disk)) {
        (void)disk->Ops.on_event(disk->DiskCtx, event_record);
        AkDiskGateLeave(disk);
    }

    AkDiskFinishTeardown(disk, session, AK_STATUS_SUCCESS);
}

void AkDiskTeardownSession(
    AK_SESSION* session,
    AK_DISK* disk)
{
    LONG state;

    (void)session;
    if (disk == NULL) {
        return;
    }

    state = AkAtomicRead(&disk->Lifecycle);
    for (;;) {
        if (state == AkStateClosed) {
            return;
        }
        if (state == AkStateRemoving) {
            if (disk->TeardownDone != NULL) {
                (void)WaitForSingleObject(disk->TeardownDone, INFINITE);
            }
            return;
        }
        if (AkAtomicCas(&disk->Lifecycle, AkStateRemoving, state) == state) {
            break;
        }
        state = AkAtomicRead(&disk->Lifecycle);
    }

    AkDiskTeardown(disk, FALSE, AK_STATUS_SUCCESS);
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
        AcquireSRWLockExclusive(&disk->StateLock);
        disk->LastError = status;
        ReleaseSRWLockExclusive(&disk->StateLock);
    }
}

void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    AK_SESSION* session;

    if (disk == NULL) {
        return;
    }

    session = AkDiskAcquireSession(disk);
    if (session != NULL) {
        AkSessionRecordCommandFailure(session, status);
        AkObjectRelease(&session->Header);
    }
    AkDiskStoreLastError(disk, status);
}

void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    AK_SESSION* session;

    if (disk == NULL) {
        return;
    }

    session = AkDiskAcquireSession(disk);
    if (session != NULL) {
        AkSessionRecordProtocolFailure(session, status);
        AkObjectRelease(&session->Header);
    }
    AkDiskStoreLastError(disk, status);
}

void AkDiskRecordReadSlotPost(
    AK_DISK* disk)
{
    (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.ReadSlotPosts);
}

void AkDiskRecordReadSlotCompletion(
    AK_DISK* disk)
{
    (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.ReadSlotCompletions);
}

void AkDiskRecordWriteSlotPost(
    AK_DISK* disk)
{
    (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.WriteSlotPosts);
}

void AkDiskRecordWriteSlotCompletion(
    AK_DISK* disk)
{
    (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.WriteSlotCompletions);
}

void AkDiskRecordFinalWrite(
    AK_DISK* disk,
    BOOLEAN committed)
{
    if (committed) {
        (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.FinalWriteCommitted);
    } else {
        (void)InterlockedIncrement64((volatile LONG64*)&disk->Stats.FinalWriteRejected);
    }
}

void AkDiskQueueResponse(
    AK_DISK* disk,
    AK_RESPONSE_TYPE type,
    UINT64 event_id,
    UINT32 total_seq,
    UINT32 flags,
    AK_STATUS status)
{
    AK_RESPONSE response;

    if ((disk == NULL) || (disk->Session == NULL)) {
        return;
    }

    (void)memset(&response, 0, sizeof(response));
    response.Type = type;
    response.TargetId = disk->Params.TargetId;
    response.DiskRuntimeId = disk->DiskRuntimeId;
    response.EventId = event_id;
    response.TotalSeq = total_seq;
    response.Flags = flags;
    response.Status = status;
    AkSessionQueueResponse(disk->Session, &response);
}

void AkDiskWaitSet(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage,
    UINT32 workers_total)
{
    UINT64 now;

    if (disk == NULL) {
        return;
    }

    now = AkTickMs();
    AcquireSRWLockExclusive(&disk->WaitLock);
    if (stage == AkDiskWaitStageIdle) {
        disk->WaitState.Stage = AkDiskWaitStageIdle;
        disk->WaitState.WorkersRemaining = 0u;
    } else {
        if (disk->WaitState.Stage != stage) {
            disk->WaitState.Generation += 1u;
            disk->WaitState.StageStartTick = now;
        }
        disk->WaitState.Stage = stage;
        disk->WaitState.WorkersTotal = workers_total;
        disk->WaitState.WorkersRemaining = workers_total;
    }
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

void AkDiskWaitSetWorkers(
    AK_DISK* disk,
    UINT32 workers_remaining)
{
    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WaitLock);
    disk->WaitState.WorkersRemaining = workers_remaining;
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

void AkDiskWaitClear(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WaitLock);
    disk->WaitState.Stage = AkDiskWaitStageIdle;
    disk->WaitState.StageElapsedMs = 0u;
    disk->WaitState.WorkersRemaining = 0u;
    ReleaseSRWLockExclusive(&disk->WaitLock);
}

AK_STATUS AkDiskStartReadPlane(
    AK_DISK* disk)
{
    AK_STATUS status;

    status = AkReadPlaneStart(disk);
    if (status == AK_STATUS_SUCCESS) {
        AkAtomicSet(&disk->ReadPlaneStarted, 1);
    }
    return status;
}

AK_STATUS AkDiskStartWritePlane(
    AK_DISK* disk)
{
    AK_STATUS status;

    status = AkWritePlaneStart(disk);
    if (status == AK_STATUS_SUCCESS) {
        AkAtomicSet(&disk->WritePlaneStarted, 1);
    }
    return status;
}

void AkDiskJoinReadPlane(
    AK_DISK* disk)
{
    AkReadPlaneJoin(disk);
    AkAtomicSet(&disk->ReadPlaneStarted, 0);
}

void AkDiskJoinWritePlane(
    AK_DISK* disk)
{
    AkWritePlaneJoin(disk);
    AkAtomicSet(&disk->WritePlaneStarted, 0);
}

void AkDiskDestroy(
    AK_OBJECT_HEADER* object)
{
    AK_DISK* disk;

    if (object == NULL) {
        return;
    }

    disk = (AK_DISK*)object;
    if (disk->Session != NULL) {
        AK_SESSION* session;

        session = disk->Session;
        disk->Session = NULL;
        AkObjectRelease(&session->Header);
    }
    AkDiskStagingDestroy(disk);
    AkFree(disk->ReadWorkers);
    disk->ReadWorkers = NULL;
    AkFree(disk->WriteWorkers);
    disk->WriteWorkers = NULL;

    if (disk->StopEvent != NULL) {
        CloseHandle(disk->StopEvent);
        disk->StopEvent = NULL;
    }
    if (disk->StartEvent != NULL) {
        CloseHandle(disk->StartEvent);
        disk->StartEvent = NULL;
    }
    if (disk->TeardownDone != NULL) {
        CloseHandle(disk->TeardownDone);
        disk->TeardownDone = NULL;
    }
    AkFree(disk);
}

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_HANDLE_TABLE* handle_table,
    AK_DISK_HANDLE* out_disk)
{
    AK_DISK* disk;
    AK_STATUS status;
    UINT32 read_capacity;
    UINT32 write_capacity;
    UINT32 read_active;
    UINT32 write_active;

    if (out_disk != NULL) {
        *out_disk = 0u;
    }
    if ((session == NULL) || (params == NULL) || (disk_ops == NULL) ||
        (handle_table == NULL) || (out_disk == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskValidateParams(params, disk_ops);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    disk = (AK_DISK*)AkAllocZero(sizeof(*disk));
    if (disk == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->Header.RefCount = 1;
    disk->Header.Type = (UINT32)AkObjectTypeDisk;
    disk->Header.Destroy = AkDiskDestroy;
    disk->Params = *params;
    disk->Ops = *disk_ops;
    disk->DiskCtx = disk_ctx;
    disk->PageDelivery = params->PageDelivery != 0u;
    disk->DiskRuntimeId = AkSessionNextTxId(session);
    AkAtomicSet(&disk->Lifecycle, AkStateInit);
    AkAtomicSet(&disk->StopRequested, 0);
    AkAtomicSet(&disk->TeardownStarted, 0);
    InitializeSRWLock(&disk->StateLock);
    InitializeSRWLock(&disk->StatsLock);
    InitializeSRWLock(&disk->StagingLock);
    InitializeSRWLock(&disk->WaitLock);
    AkDiskGateInitialize(disk);

    if (disk->PageDelivery) {
        read_capacity = 0u;
        read_active = 0u;
        write_capacity = 0u;
        write_active = 0u;
    } else {
        read_capacity = AkCeilDivU32(params->QueueDepth, params->ReadWorkerCount);
        if (read_capacity == 0u) {
            read_capacity = 1u;
        }
        if (read_capacity > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS) {
            read_capacity = (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS;
        }
        read_active = (read_capacity > AK_INITIAL_BATCH_ACTIVE_SLOTS)
            ? AK_INITIAL_BATCH_ACTIVE_SLOTS
            : read_capacity;
        write_capacity = AkCeilDivU32(params->QueueDepth, params->WriteWorkerCount);
        if (write_capacity == 0u) {
            write_capacity = 1u;
        }
        if (write_capacity > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) {
            write_capacity = (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS;
        }
        write_active = (write_capacity > AK_INITIAL_BATCH_ACTIVE_SLOTS)
            ? AK_INITIAL_BATCH_ACTIVE_SLOTS
            : write_capacity;
    }
    AkAtomicSet(&disk->ReadBatchCapacity, (LONG)read_capacity);
    AkAtomicSet(&disk->ReadBatchActive, (LONG)read_active);
    AkAtomicSet(&disk->WriteBatchCapacity, (LONG)write_capacity);
    AkAtomicSet(&disk->WriteBatchActive, (LONG)write_active);
    disk->ReadWorkerCount = disk->PageDelivery ? 0u : params->ReadWorkerCount;
    disk->WriteWorkerCount = disk->PageDelivery ? 0u : params->WriteWorkerCount;

    if (!disk->PageDelivery) {
        UINT32 ring_capacity;

        /* Window = the last QueueDepth finalized events, allocated once. */
        ring_capacity = params->QueueDepth;
        if (ring_capacity == 0u) {
            ring_capacity = 1u;
        }
        disk->FinalizedWrites = (AK_FINALIZED_WRITE*)AkAllocZero(
            (size_t)ring_capacity * sizeof(disk->FinalizedWrites[0]));
        if (disk->FinalizedWrites == NULL) {
            AkObjectRelease(&disk->Header);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
        disk->FinalizedWriteCapacity = ring_capacity;
    }

    disk->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    disk->StartEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    disk->TeardownDone = CreateEventW(NULL, TRUE, FALSE, NULL);
    if ((disk->StopEvent == NULL) ||
        (disk->StartEvent == NULL) ||
        (disk->TeardownDone == NULL)) {
        AkObjectRelease(&disk->Header);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AkObjectAddRef(&session->Header);
    disk->Session = session;

    status = AkDiskResolveAndRegister(session, disk);
    if (status != AK_STATUS_SUCCESS) {
        AkObjectRelease(&session->Header);
        disk->Session = NULL;
        AkObjectRelease(&disk->Header);
        return status;
    }

    status = AkHandleAllocate(handle_table, &disk->Header, &disk->Handle);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRemoveDisk(session, disk);
        disk->Session = NULL;
        AkObjectRelease(&session->Header);
        AkObjectRelease(&disk->Header);
        return status;
    }

    AkAtomicSet(&disk->Lifecycle, AkStateStarting);

    if (!disk->PageDelivery) {
        status = AkDiskStartReadPlane(disk);
        if (status == AK_STATUS_SUCCESS) {
            status = AkDiskStartWritePlane(disk);
        }
        if (status != AK_STATUS_SUCCESS) {
            AkDiskSignalStop(disk);
            AkDiskJoinReadPlane(disk);
            AkDiskJoinWritePlane(disk);
            AkSessionRemoveDisk(session, disk);
            AkHandleRetire(handle_table, disk->Handle, AkObjectTypeDisk);
            disk->Handle = 0u;
            disk->Session = NULL;
            AkObjectRelease(&session->Header);
            AkObjectRelease(&disk->Header);
            return status;
        }
    }

    status = AkDiskSendCreate(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSignalStop(disk);
        SetEvent(disk->StartEvent);
        AkDiskJoinReadPlane(disk);
        AkDiskJoinWritePlane(disk);
        AkDiskGateClose(disk);
        AkDiskGateWaitEmpty(disk);
        AkSessionRemoveDisk(session, disk);
        AkHandleRetire(handle_table, disk->Handle, AkObjectTypeDisk);
        disk->Handle = 0u;
        disk->Session = NULL;
        AkObjectRelease(&session->Header);
        AkObjectRelease(&disk->Header);
        return status;
    }

    AkAtomicSet(&disk->Lifecycle, AkStateRunning);
    SetEvent(disk->StartEvent);
    *out_disk = disk->Handle;

    AkDiskQueueResponse(
        disk,
        AkResponseDiskOnline,
        0ull,
        0u,
        0u,
        AK_STATUS_SUCCESS);

    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;
}
