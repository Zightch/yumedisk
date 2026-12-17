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

    /* Deadline 只限制准备前的写栅栏。交付后即使晚归也取驱动的裁决。 */
    if (!AkStopRemainingMs(event_record->Deadline) ||
        !AkDiskWritePlaneDrainCompleted(disk, event_record->Deadline) ||
        !AkStopRemainingMs(event_record->Deadline)) return;

    /* 一次准入覆盖整对回调，拆除不能在应答期间释放 DiskCtx。 */
    if (!AkDiskGateEnter(disk)) return;
    AkEventBuildHostRecord(disk, AkDiskEventStopRequest, event_record->Flags,
                           event_record->Status, &host_event);
    event_result = disk->Ops.on_event(disk->DiskCtx, &host_event);

    ack_status = AK_STATUS_CANCELLED;
    if (event_result == AkEventHandled) {
        ack_status = AK_STATUS_SUCCESS;
    } else if (event_result == AkEventFailed) {
        ack_status = AK_STATUS_UNSUCCESSFUL;
    }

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
    } else if (event_result == AkEventHandled) {
        /* SCSI 已提交 Removing。关普通回调入口，归还租约和 join 仍由拆除路径收尾。 */
        AkDiskGateClose(disk);
        AkDiskSignalStop(disk);
    }

    host_event.Type = AkDiskEventStopResult;
    host_event.Status = status;
    (void)disk->Ops.on_event(disk->DiskCtx, &host_event);
    AkDiskGateLeave(disk);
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
    AK_ASYNC_IO* io = &session->EventIo;
    AK_MESSAGE_BUFFER* request = &session->EventRequest;
    AK_STATUS status;
    HANDLE wait_handles[2];
    BOOLEAN first = TRUE;

    wait_handles[0] = io->Overlapped.hEvent;
    wait_handles[1] = session->StopEvent;
    while (AkAtomicRead(&session->Stopping) == 0) {
        HANDLE file;
        UINT64 session_id;
        YUMEDISK_DISK_EVENT event_record = {0};
        DWORD bytes_transferred = 0u;

        status = AkSessionGetTransport(session, &file, &session_id);
        if (status == AK_STATUS_SUCCESS) {
            status = AkProtocolPreparePostEventSlot(request, session_id, AkSessionNextTxId(session));
            if (status != AK_STATUS_SUCCESS) AkSessionRecordProtocolFailure(session, status);
        }
        if (status == AK_STATUS_SUCCESS) {
            status = AkProtocolAsyncIoBegin(file, request, &event_record, sizeof(event_record), io);
        }
        if (first) {
            AkSessionEventStarted(session, status);
            if (status != AK_STATUS_SUCCESS) break;
            first = FALSE;
        }
        if (status == AK_STATUS_SUCCESS) {
            DWORD wait = WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0) {
                DWORD error = GetLastError();
                /* Even a failed wait must retire the request before the stack
                   output buffer and event can go out of scope. */
                AkProtocolAsyncIoCancel(file, io);
                (void)AkProtocolAsyncIoFinish(file, io, NULL);
                if (wait != WAIT_OBJECT_0 + 1u) {
                    AkSessionRecordCommandFailure(session, AkStatusFromWin32(error));
                    AkSessionSetBroken(session, AK_STATUS_UNSUCCESSFUL);
                }
                break;
            }
            status = AkProtocolAsyncIoFinish(file, io, &bytes_transferred);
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

        if (bytes_transferred != (DWORD)sizeof(event_record)) {
            AkSessionRecordProtocolFailure(session, AK_STATUS_UNSUCCESSFUL);
            AkSessionSetBroken(session, AK_STATUS_UNSUCCESSFUL);
            break;
        }
        AkEventDispatch(session, &event_record);
    }

    return 0u;
}
