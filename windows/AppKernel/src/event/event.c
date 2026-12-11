#include "event/event.h"

#include "disk/disk.h"

static BOOLEAN AkEventKindValid(
    UINT32 kind)
{
    return (kind == (UINT32)YumeDiskDiskEventTargetRemoved) ||
        (kind == (UINT32)YumeDiskDiskEventStopPending);
}

static void AkEventBuildHostRecord(
    AK_DISK* disk,
    AK_DISK_EVENT_TYPE type,
    UINT32 flags,
    AK_STATUS status,
    AK_DISK_EVENT* out_event)
{
    (void)memset(out_event, 0, sizeof(*out_event));
    out_event->Type = type;
    out_event->TargetId = disk->Params.TargetId;
    out_event->DiskRuntimeId = disk->DiskRuntimeId;
    out_event->Flags = flags;
    out_event->Status = status;
}

static void AkEventHandleStopPending(
    AK_SESSION* session,
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK_EVENT host_event;
    AK_EVENT_RESULT event_result;
    AK_STATUS ack_status;
    UINT32 adopted_count;
    UINT32 remaining_count;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;

    AkAtomicSet(&disk->LastTakeTaken, 0);
    AkAtomicSet(&disk->LastTakeRemaining, 0);
    AkAtomicSet(&disk->TakeCalled, 0);
    AkAtomicSet(&disk->PendingStopAttempt, (LONG)event_record->Flags);

    AkEventBuildHostRecord(
        disk,
        AkDiskEventStopPending,
        event_record->Flags,
        (AK_STATUS)event_record->Status,
        &host_event);

    event_result = AkEventNotHandled;
    if (AkDiskGateEnter(disk)) {
        event_result = disk->Ops.on_event(disk->DiskCtx, &host_event);
        AkDiskGateLeave(disk);
    }

    ack_status = AK_STATUS_CANCELLED;
    if (event_result == AkEventHandled) {
        ack_status = AK_STATUS_SUCCESS;
    } else if (event_result == AkEventFailed) {
        ack_status = AK_STATUS_UNSUCCESSFUL;
    }

    if (AkAtomicRead(&disk->TakeCalled) != 0) {
        adopted_count = (UINT32)AkAtomicRead(&disk->LastTakeTaken);
        remaining_count = (UINT32)AkAtomicRead(&disk->LastTakeRemaining);
    } else {
        UINT64 remaining;

        adopted_count = 0u;
        remaining = AkAtomicRead64(&disk->StagingFragments);
        remaining_count = (remaining > (UINT64)MAXDWORD)
            ? (UINT32)MAXDWORD
            : (UINT32)remaining;
    }

    status = AkSessionGetTransport(session, &file, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolAdoptStagingAck(
            file,
            session_id,
            disk->Params.TargetId,
            (LONG)ack_status,
            adopted_count,
            remaining_count,
            event_record->Flags);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
        }
    } else {
        AkDiskRecordCommandFailure(disk, status);
    }

    AkAtomicSet(&disk->PendingStopAttempt, 0);
    AkAtomicSet(&disk->TakeCalled, 0);
}

void AkEventDispatch(
    AK_SESSION* session,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK* disk;

    if ((session == NULL) || (event_record == NULL)) {
        return;
    }

    disk = AkSessionFindDiskByTarget(session, event_record->TargetId);
    if (disk == NULL) {
        return;
    }

    if (event_record->EventKind == (UINT32)YumeDiskDiskEventTargetRemoved) {
        AK_DISK_EVENT host_event;

        AkEventBuildHostRecord(
            disk,
            AkDiskEventTargetRemoved,
            0u,
            (AK_STATUS)event_record->Status,
            &host_event);

        /* Stop the data plane first, then deliver TargetRemoved as the last
           host callback and retire the handle after it returns. */
        AkDiskHandleTargetRemoved(disk, &host_event);
    } else if (event_record->EventKind == (UINT32)YumeDiskDiskEventStopPending) {
        AkEventHandleStopPending(session, disk, event_record);
    }

    AkObjectRelease(&disk->Header);
}

DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context)
{
    AK_SESSION* session;
    AK_MESSAGE_BUFFER request;
    AK_ASYNC_IO async;
    BOOLEAN request_ready;
    BOOLEAN async_ready;

    session = (AK_SESSION*)context;
    if (session == NULL) {
        return 0u;
    }

    request_ready = FALSE;
    async_ready = FALSE;
    (void)memset(&request, 0, sizeof(request));
    (void)memset(&async, 0, sizeof(async));

    if (AkProtocolMessageAllocate(
            YumeDiskCommandPostEventSlot,
            (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
            (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
            &request) == AK_STATUS_SUCCESS) {
        request_ready = TRUE;
    }
    if (request_ready &&
        (AkProtocolAsyncIoInitialize(&async) != AK_STATUS_SUCCESS)) {
        async_ready = FALSE;
    } else if (request_ready) {
        async_ready = TRUE;
    }

    if (!request_ready || !async_ready) {
        AkSessionRecordCommandFailure(session, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkSessionSetBroken(session, AK_STATUS_INSUFFICIENT_RESOURCES);
        if (request_ready) {
            AkProtocolMessageRelease(&request);
        }
        AkObjectRelease(&session->Header);
        return 0u;
    }

    for (;;) {
        HANDLE file;
        UINT64 session_id;
        UINT64 tx_id;
        YUMEDISK_DISK_EVENT event_record;
        AK_STATUS status;
        DWORD wait_status;
        DWORD bytes_transferred;
        HANDLE wait_handles[2];

        if (AkAtomicRead(&session->Stopping) != 0) {
            break;
        }

        status = AkSessionGetTransport(session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            if (AkAtomicRead(&session->Stopping) == 0) {
                AkSessionRecordCommandFailure(session, status);
            }
            break;
        }

        tx_id = AkSessionNextTxId(session);
        status = AkProtocolPreparePostEventSlot(
            &request,
            session_id,
            0u,
            tx_id);
        if (status != AK_STATUS_SUCCESS) {
            AkSessionRecordProtocolFailure(session, status);
            AkSessionSetBroken(session, status);
            break;
        }

        (void)memset(&event_record, 0, sizeof(event_record));
        status = AkProtocolAsyncIoBegin(
            file,
            request.Message,
            request.Size,
            &event_record,
            (DWORD)sizeof(event_record),
            &async);
        if (status != AK_STATUS_SUCCESS) {
            if (AkAtomicRead(&session->Stopping) != 0) {
                break;
            }
            AkSessionRecordCommandFailure(session, status);
            if (AkSessionIsRunning(session) &&
                (AkAtomicRead(&session->Stopping) == 0) &&
                AkStatusIsRetryable(status)) {
                AkDelayMs(AK_CONTROL_RETRY_DELAY_MS);
                continue;
            }
            if (AkAtomicRead(&session->Stopping) == 0) {
                AkSessionSetBroken(session, status);
            }
            break;
        }

        wait_handles[0] = async.Overlapped.hEvent;
        wait_handles[1] = session->StopEvent;
        wait_status = WaitForMultipleObjects(
            2u,
            wait_handles,
            FALSE,
            INFINITE);
        if (wait_status == (WAIT_OBJECT_0 + 1u)) {
            (void)AkProtocolAsyncIoCancel(file, &async);
            (void)WaitForSingleObject(async.Overlapped.hEvent, INFINITE);
            (void)AkProtocolAsyncIoFinish(file, &async, NULL);
            break;
        }
        if (wait_status != WAIT_OBJECT_0) {
            AkSessionRecordCommandFailure(
                session,
                AkStatusFromWin32(GetLastError()));
            AkSessionSetBroken(session, AK_STATUS_UNSUCCESSFUL);
            break;
        }

        bytes_transferred = 0u;
        status = AkProtocolAsyncIoFinish(file, &async, &bytes_transferred);
        if (status != AK_STATUS_SUCCESS) {
            if (AkAtomicRead(&session->Stopping) != 0) {
                break;
            }
            AkSessionRecordCommandFailure(session, status);
            if (AkSessionIsRunning(session) &&
                (AkAtomicRead(&session->Stopping) == 0) &&
                AkStatusIsRetryable(status)) {
                AkDelayMs(AK_CONTROL_RETRY_DELAY_MS);
                continue;
            }
            if (AkAtomicRead(&session->Stopping) == 0) {
                AkSessionSetBroken(session, status);
            }
            break;
        }

        if (bytes_transferred < (DWORD)sizeof(event_record)) {
            AkSessionRecordProtocolFailure(session, AK_STATUS_UNSUCCESSFUL);
            continue;
        }
        if (!AkEventKindValid(event_record.EventKind)) {
            continue;
        }

        AkEventDispatch(session, &event_record);
    }

    AkProtocolAsyncIoDestroy(&async);
    AkProtocolMessageRelease(&request);
    AkObjectRelease(&session->Header);
    return 0u;
}
