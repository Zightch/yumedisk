#include "event/event.h"

#include "disk/disk.h"

static BOOLEAN AkEventKindValid(
    UINT32 kind)
{
    return (kind == (UINT32)YumeDiskDiskEventDeviceRemoved) ||
        (kind == (UINT32)YumeDiskDiskEventStopRequest);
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
    out_event->DiskRuntimeId = disk->DiskRuntimeId;
    out_event->Flags = flags;
    out_event->Status = status;
}

static void AkEventHandleStopRequest(
    AK_SESSION* session,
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

    /*
     * 驱动先等所有 close 确认项都送进结果缓冲，才投这条 StopRequest。先把
     * 已经完成的批结果处理完（含 closed 的提交/回滚），上层接管 staging 时
     * 才不会把已失败事件的数据带进介质。顺序前提写在 io-lifecycle.md。
     */
    AkDiskWritePlaneDrainCompleted(disk);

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

    status = AkSessionGetTransport(session, &file, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolStopResponse(
            file,
            session_id,
            disk->Handle,
            (LONG)ack_status,
            event_record->Flags);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
        }
    } else {
        AkDiskRecordCommandFailure(disk, status);
    }
}

static void AkEventDeliverRecord(
    AK_SESSION* session,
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
        AkEventHandleStopRequest(session, disk, event_record);
    }
}

/* 记录上界由 KMDF 侧决定：每个盘行只有一条待交付的 StopRequest（新 attempt
   替换旧记录）和一条 DeviceRemoved，所以两个槽位就够；这里按同一规则把新
   attempt 放进 StopRequest 槽，旧的过期 attempt 不再交给宿主（驱动已经按
   ack 窗口超时判定，迟到的 StopResponse 也会被 attempt 号拒绝）。 */
static void AkEventCacheLocked(
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record)
{
    UINT32 slot;

    if (event_record->EventKind == (UINT32)YumeDiskDiskEventStopRequest) {
        slot = (UINT32)AkDiskPendingStopRequest;
        if (disk->PendingEventValid[slot] &&
            (disk->PendingEvents[slot].Flags == event_record->Flags)) {
            return;
        }
    } else {
        slot = (UINT32)AkDiskPendingDeviceRemoved;
        /* 一个盘行 generation 只发一次 DeviceRemoved；重复到达保留第一条。 */
        if (disk->PendingEventValid[slot]) {
            return;
        }
    }

    disk->PendingEvents[slot] = *event_record;
    disk->PendingEventValid[slot] = TRUE;
}

void AkEventHandleForDisk(
    AK_SESSION* session,
    AK_DISK* disk,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK_PUBLISH_STATE state;

    AcquireSRWLockExclusive(&disk->PublishLock);
    state = disk->PublishState;
    if (state == AkDiskPublishStarting) {
        AkEventCacheLocked(disk, event_record);
        ReleaseSRWLockExclusive(&disk->PublishLock);
        return;
    }
    ReleaseSRWLockExclusive(&disk->PublishLock);

    if (state == AkDiskPublishPublished) {
        AkEventDeliverRecord(session, disk, event_record);
    }
}

void AkEventPublishLocked(
    AK_SESSION* session,
    AK_DISK* disk)
{
    YUMEDISK_DISK_EVENT records[AK_DISK_PENDING_EVENT_MAX];
    BOOLEAN valid[AK_DISK_PENDING_EVENT_MAX];
    UINT32 index;

    for (index = 0u; index < AK_DISK_PENDING_EVENT_MAX; ++index) {
        records[index] = disk->PendingEvents[index];
        valid[index] = disk->PendingEventValid[index];
        disk->PendingEventValid[index] = FALSE;
    }
    disk->PublishState = AkDiskPublishPublished;

    /* 槽位顺序固定为 StopRequest、DeviceRemoved，与 KMDF 发布顺序一致。 */
    for (index = 0u; index < AK_DISK_PENDING_EVENT_MAX; ++index) {
        if (valid[index]) {
            AkEventDeliverRecord(session, disk, &records[index]);
        }
    }
}

void AkEventDiscardLocked(
    AK_DISK* disk)
{
    UINT32 index;

    disk->PublishState = AkDiskPublishFailed;
    for (index = 0u; index < AK_DISK_PENDING_EVENT_MAX; ++index) {
        disk->PendingEventValid[index] = FALSE;
    }
}

void AkEventDispatch(
    AK_SESSION* session,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK* disk;

    if ((session == NULL) || (event_record == NULL)) {
        return;
    }

    disk = AkSessionFindDiskByHandle(session, event_record->DiskHandle);
    if (disk == NULL) {
        return;
    }

    AkEventHandleForDisk(session, disk, event_record);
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
