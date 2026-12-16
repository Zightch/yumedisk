#include "event/event.h"

#include "data/write.h"
#include "disk/disk.h"

static void AkEventBuildHostRecord(
    AK_DISK* disk,
    AK_DISK_EVENT_TYPE type,
    UINT32 flags,
    AK_STATUS status,
    AK_DISK_EVENT* out_event)
{
    (void)memset(out_event, 0, sizeof(*out_event));
    out_event->Type = type;
    out_event->DiskRuntimeId = disk->DiskRuntimeId;
    out_event->Flags = flags;
    out_event->Status = status;
}

static void AkEventHandleStopRequest(
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK_EVENT host_event;
    AK_EVENT_RESULT event_result;
    AK_STATUS ack_status;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;

    AkEventBuildHostRecord(
        disk,
        AkDiskEventStopRequest,
        event_record->Flags,
        (AK_STATUS)event_record->Status,
        &host_event);

    /* 先处理已完成批中的写终态，再让宿主接管 staging。 */
    if (!AkStopRemainingMs(event_record->Deadline) ||
        !AkDiskWritePlaneDrainCompleted(disk, event_record->Deadline) ||
        !AkStopRemainingMs(event_record->Deadline)) return;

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

    if (!AkStopRemainingMs(event_record->Deadline)) return;
    status = AkSessionGetTransport(disk->Session, &file, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolStopResponse(
            file,
            session_id,
            disk->Handle,
            (LONG)ack_status,
            event_record->Flags);
    }
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
    }
}

static void AkEventDeliverRecord(
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record)
{
    if (event_record->EventKind == (UINT32)YumeDiskDiskEventDeviceRemoved) {
        AK_DISK_EVENT host_event;

        AkEventBuildHostRecord(
            disk,
            AkDiskEventDeviceRemoved,
            0u,
            (AK_STATUS)event_record->Status,
            &host_event);

        /* Stop the data plane first, then deliver DeviceRemoved as the last
           host callback and retire the handle after it returns. */
        AkDiskHandleDeviceRemoved(disk, &host_event);
    } else if (event_record->EventKind == (UINT32)YumeDiskDiskEventStopRequest) {
        AkEventHandleStopRequest(disk, event_record);
    }
}

static void AkEventCacheLocked(AK_DISK* disk, const YUMEDISK_DISK_EVENT* record)
{
    if (record->EventKind == YumeDiskDiskEventStopRequest) {
        /* 新 attempt 替换超时的旧请求，同一 attempt 保留首条。 */
        if (!disk->PendingStop.EventKind || disk->PendingStop.Flags != record->Flags) {
            disk->PendingStop = *record;
        }
    } else if (!disk->PendingRemoval.EventKind) {
        disk->PendingRemoval = *record;
    }
}

void AkEventDispatch(AK_SESSION* session, const YUMEDISK_DISK_EVENT* record)
{
    AK_DISK* disk;
    LONG state;
    if (record->EventKind != YumeDiskDiskEventDeviceRemoved &&
        record->EventKind != YumeDiskDiskEventStopRequest) {
        return;
    }
    disk = AkSessionFindDiskByHandle(session, record->DiskHandle);
    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->PublishLock);
    state = AkAtomicRead(&disk->Lifecycle);
    if (state == AkStateStarting) {
        AkEventCacheLocked(disk, record);
    }
    ReleaseSRWLockExclusive(&disk->PublishLock);

    if (state != AkStateStarting && state != AkStateClosed) {
        AkEventDeliverRecord(disk, record);
    }
    AkObjectRelease(&disk->Header);
}

void AkEventDeliverPendingLocked(AK_DISK* disk)
{
    /* 每个盘只发布一次，按 KMDF 的顺序先处理 StopRequest。 */
    if (disk->PendingStop.EventKind) {
        AkEventDeliverRecord(disk, &disk->PendingStop);
    }
    if (disk->PendingRemoval.EventKind) {
        AkEventDeliverRecord(disk, &disk->PendingRemoval);
    }
}

DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context)
{
    AK_SESSION* session = (AK_SESSION*)context;
    AK_MESSAGE_BUFFER request = {0};
    AK_ASYNC_IO async = {0};
    AK_STATUS status;
    HANDLE wait_handles[2];

    if (session == NULL) {
        return 0u;
    }
    status = AkProtocolMessageAllocate(
        (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE, &request);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolAsyncIoInitialize(&async);
    }
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionSetBroken(session, status);
        goto cleanup;
    }

    wait_handles[0] = async.Overlapped.hEvent;
    wait_handles[1] = session->StopEvent;
    while (AkAtomicRead(&session->Stopping) == 0) {
        HANDLE file;
        UINT64 session_id;
        YUMEDISK_DISK_EVENT event_record = {0};
        DWORD bytes_transferred = 0u;

        status = AkSessionGetTransport(session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            if (AkAtomicRead(&session->Stopping) == 0) {
                AkSessionRecordCommandFailure(session, status);
            }
            break;
        }

        status = AkProtocolPreparePostEventSlot(&request, session_id, AkSessionNextTxId(session));
        if (status != AK_STATUS_SUCCESS) {
            AkSessionRecordProtocolFailure(session, status);
            AkSessionSetBroken(session, status);
            break;
        }
        status = AkProtocolAsyncIoBegin(file, &request, &event_record, sizeof(event_record), &async);
        if (status == AK_STATUS_SUCCESS) {
            DWORD wait = WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0) {
                DWORD error = GetLastError();
                /* Even a failed wait must retire the request before the stack
                   output buffer and event can go out of scope. */
                AkProtocolAsyncIoCancel(file, &async);
                (void)AkProtocolAsyncIoFinish(file, &async, NULL);
                if (wait != WAIT_OBJECT_0 + 1u) {
                    AkSessionRecordCommandFailure(session, AkStatusFromWin32(error));
                    AkSessionSetBroken(session, AK_STATUS_UNSUCCESSFUL);
                }
                break;
            }
            status = AkProtocolAsyncIoFinish(file, &async, &bytes_transferred);
        }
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
        AkEventDispatch(session, &event_record);
    }

cleanup:
    AkProtocolAsyncIoDestroy(&async);
    AkProtocolMessageRelease(&request);
    return 0u;
}
