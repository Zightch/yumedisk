#include "disk/event/event.h"

#include "disk/state/state.h"

typedef struct AK_EVENT_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    YUMEDISK_DISK_EVENT Event;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
} AK_EVENT_SLOT_CONTEXT;

static AK_STATUS AkDiskInitializeEventSlotContext(
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;

    (void)memset(slot_context, 0, sizeof(*slot_context));

    status = AkProtocolMessageAllocate(
        YumeDiskCommandPostEventSlot,
        0u,
        0u,
        &slot_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&slot_context->RequestBuffer);
        return status;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroyEventSlotContext(
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    if (slot_context == NULL) {
        return;
    }

    AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
    AkProtocolMessageRelease(&slot_context->RequestBuffer);
}

static AK_STATUS AkDiskValidateDiskEvent(
    const YUMEDISK_DISK_EVENT* event_record)
{
    if (event_record == NULL || event_record->Reserved0 != 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (event_record->EventKind != (UINT32)YumeDiskDiskEventReserved0 &&
        event_record->EventKind != (UINT32)YumeDiskDiskEventTargetRemoved &&
        event_record->EventKind != (UINT32)YumeDiskDiskEventStopPending) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskPostEventSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    UINT64 slot_id;

    slot_id = AkSessionAllocateTxId(disk->Session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    slot_context->SlotId = slot_id;
    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));

    status = AkProtocolPreparePostEventSlot(
        &slot_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        slot_id);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        return status;
    }

    status = AkProtocolAsyncIoBegin(
        control_file,
        slot_context->RequestBuffer.Message,
        slot_context->RequestBuffer.Size,
        &slot_context->Event,
        (DWORD)sizeof(slot_context->Event),
        &slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    slot_context->Active = TRUE;
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskHandleEventSlotCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    DWORD bytes_transferred;

    slot_context->Active = FALSE;
    slot_context->SlotId = 0ull;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &slot_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
            slot_context->RetryTick = 0u;
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;
    if (AkDiskIsStopRequested(disk)) {
        (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
        slot_context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    status = AkDiskValidateDiskEvent(&slot_context->Event);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordProtocolFailure(disk, status);
        (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
        slot_context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    if ((disk->DiskOps.on_event != NULL) &&
        ((slot_context->Event.EventKind == (UINT32)YumeDiskDiskEventTargetRemoved) ||
         (slot_context->Event.EventKind == (UINT32)YumeDiskDiskEventStopPending) ||
         (slot_context->Event.EventKind == (UINT32)YumeDiskDiskEventReserved0)) &&
        AkDiskEnterHostCallback(disk)) {
        AK_DISK_EVENT event;

        (void)memset(&event, 0, sizeof(event));
        event.Type = (AK_DISK_EVENT_TYPE)slot_context->Event.EventKind;
        event.TargetId = disk->Params.TargetId;
        event.DiskRuntimeId = disk->State.DiskRuntimeId;
        event.Flags = slot_context->Event.Flags;
        event.Status = slot_context->Event.Status;
        disk->DiskOps.on_event(disk->DiskCtx, &event);
        AkDiskLeaveHostCallback(disk);
    }

    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}
DWORD WINAPI AkDiskEventWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_EVENT_SLOT_CONTEXT slot_context;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    DWORD wait_status;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    (void)memset(&slot_context, 0, sizeof(slot_context));
    shutting_down = FALSE;
    cancel_issued = FALSE;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    status = AkDiskInitializeEventSlotContext(&slot_context);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    for (;;) {
        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            if (!slot_context.Active && AkDiskIsRetryReady(slot_context.RetryTick)) {
                status = AkDiskPostEventSlotAsync(
                    disk,
                    control_file,
                    session_id,
                    &slot_context);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                }
            }
        } else {
            shutting_down = TRUE;
        }

        if (shutting_down && slot_context.Active && !cancel_issued) {
            /* 停机时不靠 REMOVE_DISK 去完成事件槽：transport 可能已经拿不到，
               驱动侧那条 PostEventSlot 会一直挂着。OS 级 CancelIoEx 保证在飞
               IOCTL 以 aborted 完成并 signal hEvent；控制句柄已关闭/失效时
               CancelIoEx 可能失败或完成不送达，那种情况由
               AkDiskStopWorkersBounded 的 5 秒预算兜底（保留盘对象，不 UAF）。 */
            (void)AkProtocolAsyncIoCancel(control_file, &slot_context.AsyncIo);
            cancel_issued = TRUE;
        }

        if (slot_context.Active &&
            (WaitForSingleObject(slot_context.AsyncIo.Overlapped.hEvent, 0u) == WAIT_OBJECT_0)) {
            status = AkDiskHandleEventSlotCompletion(disk, control_file, &slot_context);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }

        if (shutting_down && !slot_context.Active) {
            break;
        }

        if (!slot_context.Active) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
            continue;
        }

        wait_status = WaitForSingleObject(
            slot_context.AsyncIo.Overlapped.hEvent,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if ((wait_status == WAIT_TIMEOUT) || (wait_status == WAIT_OBJECT_0)) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    AkDiskDestroyEventSlotContext(&slot_context);
    return 0u;
}
