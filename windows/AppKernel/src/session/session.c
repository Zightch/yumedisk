#include "session/session.h"

#include "disk/disk.h"
#include "disk/handle/handle.h"
#include "disk/state/state.h"
#include "protocol/protocol.h"
#include "session/session_handle.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define AK_SESSION_REMOVE_ALL_RETRY_DELAY_MS 10u

typedef struct AK_SESSION_TRANSPORT_SNAPSHOT {
    HANDLE ControlFile;
    UINT64 SessionId;
    BOOLEAN TransportReady;
} AK_SESSION_TRANSPORT_SNAPSHOT;

static void AkSessionLog(
    const AK_SESSION* session,
    INT level,
    const char* format,
    ...)
{
    char buffer[512];
    va_list args;
    int written;

    if ((session == NULL) || (session->OpenParams.LogFn == NULL) || (format == NULL)) {
        return;
    }

    va_start(args, format);
    written = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (written < 0) {
        return;
    }

    buffer[sizeof(buffer) - 1u] = '\0';
    session->OpenParams.LogFn(session->OpenParams.LogCtx, level, buffer);
}

static void AkSessionRecordCommandFailure(
    AK_SESSION* session,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&session->Lock);
    session->Stats.CommandFailures += 1ull;
    session->State.LastError = status;
    ReleaseSRWLockExclusive(&session->Lock);
}

static void AkSessionRecordProtocolFailure(
    AK_SESSION* session,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&session->Lock);
    session->Stats.ProtocolFailures += 1ull;
    session->State.LastError = status;
    ReleaseSRWLockExclusive(&session->Lock);
}

static void AkSessionSetBroken(
    AK_SESSION* session,
    AK_STATUS status)
{
    AK_STATUS queue_status;

    AcquireSRWLockExclusive(&session->Lock);
    session->State.Lifecycle = AkStateBroken;
    session->State.TransportReady = FALSE;
    session->State.HeartbeatRunning = FALSE;
    session->State.LastError = status;
    ReleaseSRWLockExclusive(&session->Lock);

    queue_status = AkSessionNoticeQueuePushBroken(session, status);
    if (queue_status != AK_STATUS_SUCCESS) {
        AkSessionLog(
            session,
            3,
            "AkSessionSetBroken: enqueue session notice failed status=0x%08lX",
            (unsigned long)queue_status);
    }
}

static void AkSessionSnapshotTransport(
    AK_SESSION* session,
    AK_SESSION_TRANSPORT_SNAPSHOT* out_snapshot)
{
    AcquireSRWLockShared(&session->Lock);
    out_snapshot->ControlFile = session->ControlFile;
    out_snapshot->SessionId = session->State.SessionId;
    out_snapshot->TransportReady = session->State.TransportReady;
    ReleaseSRWLockShared(&session->Lock);
}

static void AkSessionFormatVersion(
    ULONG version_be,
    char* buffer,
    size_t buffer_size)
{
    if ((buffer == NULL) || (buffer_size == 0u)) {
        return;
    }

    (void)snprintf(
        buffer,
        buffer_size,
        "%lu.%lu.%lu.%lu",
        (unsigned long)YUMEDISK_VERSION_MAJOR(version_be),
        (unsigned long)YUMEDISK_VERSION_MINOR(version_be),
        (unsigned long)YUMEDISK_VERSION_PATCH(version_be),
        (unsigned long)YUMEDISK_VERSION_BUILD(version_be));
    buffer[buffer_size - 1u] = '\0';
}

static AK_STATUS AkSessionValidateComponentVersions(
    AK_SESSION* session,
    const YUMEDISK_KMDF_INFO* kmdf_info,
    const YUMEDISK_SCSI_INFO* scsi_info)
{
    char expected[32];
    char actual[32];

    if ((session == NULL) || (kmdf_info == NULL) || (scsi_info == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (kmdf_info->VersionBe != YUMEDISK_COMPONENT_VERSION_BE) {
        AkSessionFormatVersion(YUMEDISK_COMPONENT_VERSION_BE, expected, sizeof(expected));
        AkSessionFormatVersion(kmdf_info->VersionBe, actual, sizeof(actual));
        AkSessionLog(
            session,
            3,
            "AkOpen: KMDF version mismatch expected=%s actual=%s",
            expected,
            actual);
        return AK_STATUS_NOT_SUPPORTED;
    }

    if (scsi_info->VersionBe != YUMEDISK_COMPONENT_VERSION_BE) {
        AkSessionFormatVersion(YUMEDISK_COMPONENT_VERSION_BE, expected, sizeof(expected));
        AkSessionFormatVersion(scsi_info->VersionBe, actual, sizeof(actual));
        AkSessionLog(
            session,
            3,
            "AkOpen: SCSI version mismatch expected=%s actual=%s",
            expected,
            actual);
        return AK_STATUS_NOT_SUPPORTED;
    }

    return AK_STATUS_SUCCESS;
}

static DWORD WINAPI AkSessionHeartbeatThreadProc(
    LPVOID context)
{
    AK_SESSION* session;

    session = (AK_SESSION*)context;
    for (;;) {
        AK_SESSION_TRANSPORT_SNAPSHOT snapshot;
        DWORD wait_status;
        AK_STATUS status;

        wait_status = WaitForSingleObject(
            session->StopEvent,
            session->OpenParams.HeartbeatIntervalMs);
        if (wait_status == WAIT_OBJECT_0) {
            break;
        }

        if (wait_status != WAIT_TIMEOUT) {
            status = AkFromWin32Error(GetLastError());
            AkSessionRecordCommandFailure(session, status);
            AkSessionSetBroken(session, status);
            AkSessionLog(
                session,
                3,
                "AkHeartbeat: wait failed status=0x%08lX",
                (unsigned long)status);
            SetEvent(session->StopEvent);
            break;
        }

        AkSessionSnapshotTransport(session, &snapshot);
        if (!snapshot.TransportReady || (snapshot.ControlFile == NULL) ||
            (snapshot.ControlFile == INVALID_HANDLE_VALUE) || (snapshot.SessionId == 0ull)) {
            break;
        }

        status = AkProtocolSendHeartbeat(snapshot.ControlFile, snapshot.SessionId);
        if (status != AK_STATUS_SUCCESS) {
            AkSessionRecordCommandFailure(session, status);
            AkSessionSetBroken(session, status);
            AkSessionLog(
                session,
                3,
                "AkHeartbeat: send failed session=%llu status=0x%08lX",
                (unsigned long long)snapshot.SessionId,
                (unsigned long)status);
            SetEvent(session->StopEvent);
            break;
        }

        AcquireSRWLockExclusive(&session->Lock);
        session->Stats.HeartbeatSent += 1ull;
        ReleaseSRWLockExclusive(&session->Lock);
    }

    AcquireSRWLockExclusive(&session->Lock);
    session->State.HeartbeatRunning = FALSE;
    ReleaseSRWLockExclusive(&session->Lock);
    return 0u;
}

/* 会话级事件通道。驱动每会话只接受一个挂起的事件提交，记录自带 TargetId；
   线程拿到一条记录后按 TargetId 找到对应盘并调用它的 on_event，然后重投。
   缓冲（4 KiB）和 OVERLAPPED 都挂在会话上下文中，不按盘分配。 */
#define AK_SESSION_EVENT_BUFFER_BYTES 4096u

typedef union AK_SESSION_EVENT_RECORD {
    YUMEDISK_DISK_EVENT Event;
    UINT8 Buffer[AK_SESSION_EVENT_BUFFER_BYTES];
} AK_SESSION_EVENT_RECORD;

typedef struct AK_SESSION_EVENT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    AK_SESSION_EVENT_RECORD Record;
    HANDLE ControlFile;
    UINT64 SessionId;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
} AK_SESSION_EVENT_CONTEXT;

static AK_STATUS AkSessionValidateDiskEvent(
    const YUMEDISK_DISK_EVENT* event_record)
{
    if (event_record == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((event_record->EventKind != (UINT32)YumeDiskDiskEventReserved0) &&
        (event_record->EventKind != (UINT32)YumeDiskDiskEventTargetRemoved) &&
        (event_record->EventKind != (UINT32)YumeDiskDiskEventStopPending)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

/* 调用方必须持有 session->Lock（共享或独占）。返回已 pin 的 entry，找不到
   返回 NULL。entry 的释放只发生在 AkDiskRetireEntry 完成
   AkSessionUnregisterDiskEntry 之后，而 unregister 需要 session->Lock 独占，
   所以持锁扫描期间 entry/Object 都不会被释放；pin 之后由调用方 AkDiskUnpin。
   并发 retire 可能在检查之后、递增之前置位，调用方 pin 后要复查 Retired。 */
static AK_DISK_ENTRY* AkSessionPinDiskByTargetLocked(
    AK_SESSION* session,
    UINT32 target_id)
{
    AK_DISK_ENTRY* entry;

    entry = session->DiskListHead;
    while (entry != NULL) {
        if ((entry->Object != NULL) &&
            (entry->Object->Params.TargetId == target_id) &&
            (InterlockedCompareExchange(&entry->Retired, 0, 0) == 0)) {
            (void)InterlockedIncrement(&entry->Refs);
            return entry;
        }

        entry = entry->SessionNext;
    }

    return NULL;
}

/* 按记录里的 TargetId 找到盘并转发。事件线程不属于任何盘的 worker，因此
   用盘 entry pin 保活对象、用宿主回调闸门保证 teardown 返回后不再有回调
   进入这个盘的 disk_ctx。 */
static void AkSessionDispatchDiskEvent(
    AK_SESSION* session,
    const YUMEDISK_DISK_EVENT* event_record)
{
    AK_DISK_ENTRY* entry;
    AK_DISK* disk;
    AK_DISK_EVENT event;

    AcquireSRWLockShared(&session->Lock);
    entry = AkSessionPinDiskByTargetLocked(session, event_record->TargetId);
    ReleaseSRWLockShared(&session->Lock);
    if (entry == NULL) {
        /* 盘已经不再注册（例如 TargetRemoved 在本地删盘之后才被消费）。 */
        return;
    }

    if (AkDiskEntryIsRetired(entry)) {
        AkDiskUnpin(entry);
        return;
    }

    disk = entry->Object;
    if ((disk->DiskOps.on_event == NULL) || !AkDiskEnterHostCallback(disk)) {
        AkDiskUnpin(entry);
        return;
    }

    /* 先登记闸门再读 StopEvent：teardown 只会在这之后关闸并等回调排空，
       StopEvent 句柄在回调返回前不会被关闭。 */
    if (!AkDiskIsStopRequested(disk)) {
        (void)memset(&event, 0, sizeof(event));
        event.Type = (AK_DISK_EVENT_TYPE)event_record->EventKind;
        event.TargetId = event_record->TargetId;
        event.DiskRuntimeId = disk->State.DiskRuntimeId;
        event.Flags = event_record->Flags;
        event.Status = event_record->Status;
        disk->DiskOps.on_event(disk->DiskCtx, &event);
    }

    AkDiskLeaveHostCallback(disk);
    AkDiskUnpin(entry);
}

static AK_STATUS AkSessionPostEventSlot(
    AK_SESSION* session,
    AK_SESSION_EVENT_CONTEXT* context)
{
    AK_STATUS status;
    UINT64 slot_id;

    slot_id = AkSessionAllocateTxId(session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    context->SlotId = slot_id;
    (void)memset(&context->Record, 0, sizeof(context->Record.Event));

    /* 会话级通道：消息头 TargetId = 0，记录自己的 TargetId 由驱动填写。 */
    status = AkProtocolPreparePostEventSlot(
        &context->RequestBuffer,
        context->SessionId,
        0u,
        slot_id);
    if (status != AK_STATUS_SUCCESS) {
        context->SlotId = 0ull;
        return status;
    }

    status = AkProtocolAsyncIoBegin(
        context->ControlFile,
        context->RequestBuffer.Message,
        context->RequestBuffer.Size,
        &context->Record,
        (DWORD)sizeof(context->Record),
        &context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        context->SlotId = 0ull;
        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    context->Active = TRUE;
    context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkSessionHandleEventSlotCompletion(
    AK_SESSION* session,
    AK_SESSION_EVENT_CONTEXT* context,
    BOOLEAN shutting_down)
{
    AK_STATUS status;
    DWORD bytes_transferred;

    context->Active = FALSE;
    context->SlotId = 0ull;

    status = AkProtocolAsyncIoFinish(
        context->ControlFile,
        &context->AsyncIo,
        &bytes_transferred);
    (void)bytes_transferred;

    if (status != AK_STATUS_SUCCESS) {
        if (shutting_down) {
            (void)memset(&context->Record, 0, sizeof(context->Record.Event));
            context->RetryTick = 0u;
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    if (shutting_down) {
        (void)memset(&context->Record, 0, sizeof(context->Record.Event));
        context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    status = AkSessionValidateDiskEvent(&context->Record.Event);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordProtocolFailure(session, status);
        (void)memset(&context->Record, 0, sizeof(context->Record.Event));
        context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    AkSessionDispatchDiskEvent(session, &context->Record.Event);

    (void)memset(&context->Record, 0, sizeof(context->Record.Event));
    context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static DWORD WINAPI AkSessionEventThreadProc(
    LPVOID context)
{
    AK_SESSION* session;
    AK_SESSION_EVENT_CONTEXT* event_context;
    AK_STATUS status;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    DWORD wait_status;

    session = (AK_SESSION*)context;
    if ((session == NULL) || (session->EventContext == NULL)) {
        return 0u;
    }

    event_context = session->EventContext;
    shutting_down = FALSE;
    cancel_issued = FALSE;

    for (;;) {
        if (!shutting_down &&
            (WaitForSingleObject(session->StopEvent, 0u) == WAIT_OBJECT_0)) {
            shutting_down = TRUE;
        }

        if (!shutting_down &&
            !event_context->Active &&
            AkDiskIsRetryReady(event_context->RetryTick)) {
            status = AkSessionPostEventSlot(session, event_context);
            if (status != AK_STATUS_SUCCESS) {
                AkSessionRecordCommandFailure(session, status);
                AkSessionLog(
                    session,
                    3,
                    "AkEvents: post event slot failed status=0x%08lX",
                    (unsigned long)status);
                AkSessionSetBroken(session, status);
                shutting_down = TRUE;
            }
        }

        if (shutting_down && event_context->Active && !cancel_issued) {
            /* 停止位已置，线程不再重投。挂起提交正常由带关闭标志的
               REMOVE_ALL 完成（SCSI 的 YdSessionBeginClose → CANCELLED）；
               会话已经不可用、没有发 REMOVE_ALL 时，由 KMDF 看门狗关闭
               会话（ControlSessionClose → 同一条 YdSessionBeginClose 路径）
               完成，约 10 秒内收敛。这里仍试一次 CancelIoEx 只是延续旧
               worker 的动作，不假设它会完成 WDF 请求：请求没 MarkCancelable
               时 CancelIoEx 不保证完成它。 */
            (void)AkProtocolAsyncIoCancel(
                event_context->ControlFile,
                &event_context->AsyncIo);
            cancel_issued = TRUE;
        }

        if (event_context->Active &&
            (WaitForSingleObject(
                 event_context->AsyncIo.Overlapped.hEvent,
                 0u) == WAIT_OBJECT_0)) {
            status = AkSessionHandleEventSlotCompletion(
                session,
                event_context,
                shutting_down);
            if (status != AK_STATUS_SUCCESS) {
                AkSessionRecordCommandFailure(session, status);
                AkSessionLog(
                    session,
                    3,
                    "AkEvents: event slot completion failed status=0x%08lX",
                    (unsigned long)status);
                AkSessionSetBroken(session, status);
                shutting_down = TRUE;
            }
        }

        if (shutting_down && !event_context->Active) {
            break;
        }

        if (!event_context->Active) {
            (void)WaitForSingleObject(
                session->StopEvent,
                AK_DISK_SLOT_ENGINE_POLL_MS);
            continue;
        }

        wait_status = WaitForSingleObject(
            event_context->AsyncIo.Overlapped.hEvent,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkSessionRecordCommandFailure(session, status);
                AkSessionLog(
                    session,
                    3,
                    "AkEvents: wait failed status=0x%08lX",
                    (unsigned long)status);
                AkSessionSetBroken(session, status);
                shutting_down = TRUE;
            }
        }
    }

    AkSessionLog(
        session,
        1,
        "AkEvents: thread stopped session=%llu",
        (unsigned long long)event_context->SessionId);
    return 0u;
}

static void AkSessionDestroyEventContext(
    AK_SESSION* session)
{
    if (session->EventContext == NULL) {
        return;
    }

    AkProtocolAsyncIoDestroy(&session->EventContext->AsyncIo);
    AkProtocolMessageRelease(&session->EventContext->RequestBuffer);
    AkFree(session->EventContext);
    session->EventContext = NULL;
}

static void AkSessionStopEventThread(
    AK_SESSION* session)
{
    if (session->StopEvent != NULL) {
        SetEvent(session->StopEvent);
    }

    if (session->EventThread != NULL) {
        (void)WaitForSingleObject(session->EventThread, INFINITE);
        CloseHandle(session->EventThread);
        session->EventThread = NULL;
    }

    AkSessionDestroyEventContext(session);
}

static AK_STATUS AkSessionStartEventThread(
    AK_SESSION* session)
{
    AK_SESSION_EVENT_CONTEXT* event_context;
    AK_STATUS status;

    event_context = (AK_SESSION_EVENT_CONTEXT*)AkAllocZero(sizeof(*event_context));
    if (event_context == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    status = AkSessionAcquireTransport(
        session,
        &event_context->ControlFile,
        &event_context->SessionId);
    if (status != AK_STATUS_SUCCESS) {
        AkFree(event_context);
        return status;
    }

    status = AkProtocolMessageAllocate(
        YumeDiskCommandPostEventSlot,
        (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
        (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
        &event_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        AkFree(event_context);
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&event_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&event_context->RequestBuffer);
        AkFree(event_context);
        return status;
    }

    session->EventContext = event_context;
    session->EventThread = CreateThread(
        NULL,
        0u,
        AkSessionEventThreadProc,
        session,
        0u,
        NULL);
    if (session->EventThread == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkSessionDestroyEventContext(session);
        return status;
    }

    return AK_STATUS_SUCCESS;
}

/* 调用方必须持有 LifecycleLock 独占门。这里只释放 session 自有资源；盘
   entry 已经由 sweep 逐个 teardown+retire，session 对象本身要等 pin 归还后
   由调用方 AkFree。 */
static void AkSessionDestroyLocked(
    AK_SESSION* session)
{
    /* 正常路径已经在 AkClose 里 join 过；这里再做一次幂等清理，覆盖 AkOpen
       失败路径与将来新增的销毁入口。 */
    AkSessionStopEventThread(session);

    if (session->HeartbeatThread != NULL) {
        CloseHandle(session->HeartbeatThread);
        session->HeartbeatThread = NULL;
    }

    if (session->StopEvent != NULL) {
        CloseHandle(session->StopEvent);
        session->StopEvent = NULL;
    }

    AkSessionNoticeQueueDestroy(session);
    AkResponseQueueDestroy(session);

    if ((session->ControlFile != NULL) && (session->ControlFile != INVALID_HANDLE_VALUE)) {
        CloseHandle(session->ControlFile);
        session->ControlFile = NULL;
    }
}

/* 会话级 sweep：逐个盘走与 AkDiskRemove 相同的 teardown，然后 retire。
   调用方必须持有 LifecycleLock 独占门；create/remove 都被挡在共享门外，
   链表不会变化。必须在 retire 之前保存 SessionNext，因为 retire 会把节点
   从链表摘除。 */
static void AkSessionSweepDisksLocked(
    AK_SESSION* session,
    AK_STATUS remove_status)
{
    AK_DISK_ENTRY* entry;
    AK_DISK_ENTRY* next_entry;

    entry = session->DiskListHead;
    while (entry != NULL) {
        next_entry = entry->SessionNext;
        /* 会话销毁也经过同一套停机路径；先标 SessionSweep，让探针在进入
           join 之前就能看到这是会话级清扫而不是单盘删除。 */
        AkDiskTeardownEntry(entry, remove_status, AkDiskWaitStageSessionSweep);
        AkDiskRetireEntry(entry);
        entry = next_entry;
    }

    session->DiskListHead = NULL;
}

static void AkSessionStopHeartbeat(
    AK_SESSION* session)
{
    if (session->StopEvent != NULL) {
        SetEvent(session->StopEvent);
    }

    if (session->HeartbeatThread != NULL) {
        (void)CancelSynchronousIo(session->HeartbeatThread);
        (void)WaitForSingleObject(session->HeartbeatThread, INFINITE);
    }
}

/* 仅用于 AkOpen 失败路径：会话尚未通过句柄表发布，不可能有 pin 或盘 entry。
   这里直接销毁资源并释放对象。 */
static void AkSessionDestroy(
    AK_SESSION* session)
{
    if (session == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&session->LifecycleLock);
    AkSessionStopHeartbeat(session);
    AkSessionStopEventThread(session);
    AkSessionSweepDisksLocked(session, AK_STATUS_SUCCESS);
    AkSessionDestroyLocked(session);
    ReleaseSRWLockExclusive(&session->LifecycleLock);
    AkFree(session);
}

static BOOLEAN AkSessionDiskTargetExistsLocked(
    const AK_SESSION* session,
    UINT32 target_id)
{
    const AK_DISK_ENTRY* entry;

    entry = session->DiskListHead;
    while (entry != NULL) {
        if ((entry->Object != NULL) &&
            (entry->Object->Params.TargetId == target_id)) {
            return TRUE;
        }

        entry = entry->SessionNext;
    }

    return FALSE;
}

static AK_STATUS AkValidateOpenParams(const AK_OPEN_PARAMS* params)
{
    if (params == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->HeartbeatIntervalMs == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->InitialResponseQueueCapacity == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->InitialSessionNoticeQueueCapacity == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session)
{
    AK_SESSION* session;
    AK_SESSION_ENTRY* session_entry;
    AK_STATUS status;
    UINT64 session_id;

    if (out_session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_session = NULL;

    status = AkValidateOpenParams(params);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    session = (AK_SESSION*)AkAllocZero(sizeof(*session));
    if (session == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    session->OpenParams = *params;
    session->ResponseQueue.InitialCapacity = params->InitialResponseQueueCapacity;
    session->SessionNoticeQueue.InitialCapacity = params->InitialSessionNoticeQueueCapacity;
    InitializeSRWLock(&session->Lock);
    InitializeSRWLock(&session->LifecycleLock);
    InitializeSRWLock(&session->PinLock);
    InitializeConditionVariable(&session->PinDrainCondition);
    session->ControlFile = NULL;
    session->StopEvent = NULL;
    session->HeartbeatThread = NULL;
    session->EventThread = NULL;
    session->EventContext = NULL;
    session->DiskListHead = NULL;
    session->NextDiskRuntimeId = 1ull;
    session->NextTxId = 1ull;
    session->State.Lifecycle = AkStateStarting;
    session->State.LastError = AK_STATUS_SUCCESS;
    session->State.HeartbeatRunning = FALSE;
    session->State.TransportReady = FALSE;
    session->State.DiskCount = 0u;
    session->State.SessionId = 0ull;
    session->State.AppKernelVersionBe = AK_VERSION_BE;
    session->State.KmdfVersionBe = 0u;
    session->State.ScsiVersionBe = 0u;

    (void)memset(&session->Stats, 0, sizeof(session->Stats));

    AkSessionLog(session, 1, "AkOpen: begin");

    status = AkResponseQueueInitialize(session);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: init response queue failed status=0x%08lX", (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkSessionNoticeQueueInitialize(session);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(
            session,
            3,
            "AkOpen: init session notice queue failed status=0x%08lX",
            (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkProtocolOpenControlDevice(&session->ControlFile);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: open control device failed status=0x%08lX", (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkProtocolQueryKmdfInfo(session->ControlFile, &session->KmdfInfo, NULL);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: query KMDF info failed status=0x%08lX", (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkProtocolQueryScsiInfo(session->ControlFile, &session->ScsiInfo);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: query SCSI info failed status=0x%08lX", (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkSessionValidateComponentVersions(session, &session->KmdfInfo, &session->ScsiInfo);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordProtocolFailure(session, status);
        AkSessionDestroy(session);
        return status;
    }

    status = AkProtocolQuerySessionId(session->ControlFile, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: query session id failed status=0x%08lX", (unsigned long)status);
        AkSessionDestroy(session);
        return status;
    }

    session->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (session->StopEvent == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: create stop event failed status=0x%08lX", (unsigned long)status);
        (void)AkProtocolRemoveAllDisks(session->ControlFile, session_id, YUMEDISK_SESSION_CLOSE_FLAG);
        AkSessionDestroy(session);
        return status;
    }

    status = AkProtocolSendHeartbeat(session->ControlFile, session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: initial heartbeat failed session=%llu status=0x%08lX",
            (unsigned long long)session_id,
            (unsigned long)status);
        (void)AkProtocolRemoveAllDisks(session->ControlFile, session_id, YUMEDISK_SESSION_CLOSE_FLAG);
        AkSessionDestroy(session);
        return status;
    }

    session->HeartbeatThread = CreateThread(
        NULL,
        0u,
        AkSessionHeartbeatThreadProc,
        session,
        0u,
        NULL);
    if (session->HeartbeatThread == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(session, 3, "AkOpen: create heartbeat thread failed status=0x%08lX", (unsigned long)status);
        (void)AkProtocolRemoveAllDisks(session->ControlFile, session_id, YUMEDISK_SESSION_CLOSE_FLAG);
        AkSessionDestroy(session);
        return status;
    }

    AcquireSRWLockExclusive(&session->Lock);
    session->Stats.HeartbeatSent = 1ull;
    session->State.SessionId = session_id;
    session->State.TransportReady = TRUE;
    session->State.HeartbeatRunning = TRUE;
    session->State.Lifecycle = AkStateRunning;
    session->State.AppKernelVersionBe = AK_VERSION_BE;
    session->State.KmdfVersionBe = session->KmdfInfo.VersionBe;
    session->State.ScsiVersionBe = session->ScsiInfo.VersionBe;
    session->State.LastError = AK_STATUS_SUCCESS;
    ReleaseSRWLockExclusive(&session->Lock);

    AkSessionLog(
        session,
        1,
        "AkOpen: ready session=%llu kmdf=0x%08lX scsi=0x%08lX heartbeat_ms=%lu",
        (unsigned long long)session_id,
        (unsigned long)session->KmdfInfo.VersionBe,
        (unsigned long)session->ScsiInfo.VersionBe,
        (unsigned long)session->OpenParams.HeartbeatIntervalMs);

    /* 会话已经可用：启动会话级事件线程。旧 AppKernel 没有这条通道，驱动会
       以版本不符拒绝；版本比对本身保持不变。 */
    status = AkSessionStartEventThread(session);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionRecordCommandFailure(session, status);
        AkSessionLog(
            session,
            3,
            "AkOpen: start event thread failed status=0x%08lX",
            (unsigned long)status);
        (void)AkProtocolRemoveAllDisks(session->ControlFile, session_id, YUMEDISK_SESSION_CLOSE_FLAG);
        AkSessionDestroy(session);
        return status;
    }

    /* 资源全部就绪后才把会话发布到句柄表；失败时对象尚未被任何宿主看到，
       直接销毁即可。 */
    status = AkSessionHandleCreate(session, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        /* 事件线程可能正挂在一条提交上：先发停止信号，再用带关闭标志的
           REMOVE_ALL 让驱动以 CANCELLED 完成它，最后在 AkSessionDestroy 里
           join。 */
        SetEvent(session->StopEvent);
        (void)AkProtocolRemoveAllDisks(session->ControlFile, session_id, YUMEDISK_SESSION_CLOSE_FLAG);
        AkSessionDestroy(session);
        return status;
    }

    *out_session = AkSessionHandleFromEntry(session_entry);
    return AK_STATUS_SUCCESS;
}

static BOOLEAN AkSessionRemoveAllStatusIsRetryable(
    AK_STATUS status)
{    return (BOOLEAN)(
        (status == AK_STATUS_DEVICE_BUSY) ||
        (status == AK_STATUS_DELETE_PENDING) ||
        (status == AK_STATUS_TIMEOUT) ||
        (status == AK_STATUS_CANCELLED) ||
        (status == AK_STATUS_UNSUCCESSFUL));
}

static BOOLEAN AkSessionTransportStillReady(
    AK_SESSION* session)
{
    AK_SESSION_TRANSPORT_SNAPSHOT snapshot;

    AkSessionSnapshotTransport(session, &snapshot);
    return (BOOLEAN)(
        snapshot.TransportReady &&
        (snapshot.SessionId != 0ull) &&
        (snapshot.ControlFile != NULL) &&
        (snapshot.ControlFile != INVALID_HANDLE_VALUE));
}

/* REMOVE_ALL 与单盘 REMOVE_DISK 一样按确定结果收口：BUSY/DELETE_PENDING/
   超时/取消/协议错误在 transport 仍可用时退避重试，直到成功或确定失败。
   会话已经不可用时返回最后一次错误，由 KMDF 关闭句柄触发的 file-cleanup
   sweep 兜底。 */
static AK_STATUS AkSessionRemoveAllDisksWithRetry(
    AK_SESSION* session,
    HANDLE control_file,
    UINT64 session_id,
    ULONG flags)
{
    AK_STATUS status;

    for (;;) {
        status = AkProtocolRemoveAllDisks(control_file, session_id, flags);
        if ((status == AK_STATUS_SUCCESS) || (status == AK_STATUS_NOT_FOUND)) {
            return AK_STATUS_SUCCESS;
        }
        if (!AkSessionRemoveAllStatusIsRetryable(status) ||
            !AkSessionTransportStillReady(session)) {
            return status;
        }
        Sleep(AK_SESSION_REMOVE_ALL_RETRY_DELAY_MS);
    }
}

void AkSessionClose(AK_SESSION* session_handle)
{
    AK_SESSION_ENTRY* session_entry;
    AK_SESSION* session;
    AK_SESSION_TRANSPORT_SNAPSHOT snapshot;
    BOOLEAN already_closing;
    AK_STATUS status;

    if (session_handle == NULL) {
        return;
    }

    status = AkSessionLookupPin(session_handle, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        /* 已经 close 过或被 retire：幂等返回。 */
        return;
    }

    session = session_entry->Object;

    /* 独占 LifecycleLock：等在进行的 create/remove/notify/report 收尾，
       并挡住后续 create。sweep 期间 create 被挡在共享门上，所以 close 看到
       的链表是稳定的。 */
    AcquireSRWLockExclusive(&session->LifecycleLock);

    /* 另一个 close owner 已经取得关闭权：本次只归还 pin。Lifecycle 的所有
       写入都在 session->Lock 下，这里必须同样在锁内读，不能直接裸读。 */
    AcquireSRWLockShared(&session->Lock);
    already_closing = (BOOLEAN)(
        (session->State.Lifecycle == AkStateClosing) ||
        (session->State.Lifecycle == AkStateClosed));
    ReleaseSRWLockShared(&session->Lock);

    if (already_closing) {
        ReleaseSRWLockExclusive(&session->LifecycleLock);
        AkSessionReleaseEntry(session_entry);
        return;
    }

    AkSessionLog(session, 1, "AkClose: begin");

    AcquireSRWLockExclusive(&session->Lock);
    session->State.Lifecycle = AkStateClosing;
    session->State.LastError = AK_STATUS_SUCCESS;
    ReleaseSRWLockExclusive(&session->Lock);

    AkSessionStopHeartbeat(session);

    /* 在发送带 close flag 的 REMOVE_ALL 之前显式置停止位：事件线程看到后
       不再重投。StopHeartbeat 也会 SetEvent，这里把 close 路径的先后顺序
       写清楚；join 仍然留在 REMOVE_ALL 之后。 */
    if (session->StopEvent != NULL) {
        SetEvent(session->StopEvent);
    }

    AkSessionSnapshotTransport(session, &snapshot);
    AkSessionLog(
        session,
        1,
        "AkClose: transport=%d session=%llu handle=%d",
        (int)snapshot.TransportReady,
        (unsigned long long)snapshot.SessionId,
        (snapshot.ControlFile != NULL && snapshot.ControlFile != INVALID_HANDLE_VALUE) ? 1 : 0);
    if (snapshot.TransportReady && (snapshot.SessionId != 0ull) &&
        (snapshot.ControlFile != NULL) && (snapshot.ControlFile != INVALID_HANDLE_VALUE)) {
        status = AkSessionRemoveAllDisksWithRetry(
            session,
            snapshot.ControlFile,
            snapshot.SessionId,
            YUMEDISK_SESSION_CLOSE_FLAG);
        if (status != AK_STATUS_SUCCESS) {
            AkSessionRecordCommandFailure(session, status);
            AkSessionLog(
                session,
                3,
                "AkClose: close session command failed session=%llu status=0x%08lX",
                (unsigned long long)snapshot.SessionId,
                (unsigned long)status);
        } else {
            AkSessionLog(session, 1, "AkClose: close session command sent");
        }
    }

    /* 必须排在带关闭标志的 REMOVE_ALL 之后：SCSI 在会话关闭时会以 CANCELLED
       完成挂起的事件提交，线程才能看到完成并退出。会话不可用、没发
       REMOVE_ALL 时，同一条完成由 KMDF 看门狗关闭会话推进。 */
    AkSessionStopEventThread(session);

    AcquireSRWLockExclusive(&session->Lock);
    session->State.TransportReady = FALSE;
    session->State.HeartbeatRunning = FALSE;
    session->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&session->Lock);

    /* 唤醒阻塞在 response / notice 等待上的宿主线程，让它们尽快归还 pin；
       队列本身要等所有引用排空后才销毁。 */
    if (session->ResponseQueue.WaitEvent != NULL) {
        SetEvent(session->ResponseQueue.WaitEvent);
    }
    if (session->SessionNoticeQueue.WaitEvent != NULL) {
        SetEvent(session->SessionNoticeQueue.WaitEvent);
    }

    /* 所有盘 entry 在这里 teardown + retire；retire 之后新 lookup 一律
       NOT_FOUND，不会再产生新的 pin。 */
    AkSessionSweepDisksLocked(session, AK_STATUS_SUCCESS);

    /* 会话句柄也在独占门内 retire：之后新的 AkSessionLookupPin 一律
       NOT_FOUND，不会再产生新的会话 pin 或盘 entry 引用。 */
    AkSessionRetireEntry(session_entry);

    /* 再唤醒一次：在 retire 之前已经 pin 的 response/notice 等待者必须
       归还 pin，close 才能进入下面的引用排空。 */
    if (session->ResponseQueue.WaitEvent != NULL) {
        SetEvent(session->ResponseQueue.WaitEvent);
    }
    if (session->SessionNoticeQueue.WaitEvent != NULL) {
        SetEvent(session->SessionNoticeQueue.WaitEvent);
    }

    ReleaseSRWLockExclusive(&session->LifecycleLock);

    /* 释放独占门后等待所有外部会话 pin 与盘 entry 引用归还。remove/notify/
       report 可能正持 pin 阻塞在共享门上，持门等引用会死锁。 */
    AkSessionWaitForFinalRef(session_entry);

    /* 引用归零后才销毁队列/控制句柄：等待 response 的线程此时已经返回。
       盘对象也已经全部释放，不再有 worker 或回调访问 disk_ctx。 */
    AkSessionDestroyLocked(session);

    AkSessionLog(session, 1, "AkClose: finish");

    AkFree(session);
    AkFree(session_entry);
}

static AK_STATUS AkSessionRemoveAllDisksObject(
    AK_SESSION* session)
{
    AK_SESSION_TRANSPORT_SNAPSHOT snapshot;
    AK_STATUS status;

    /* 独占门：先等已进入的 create/remove/notify/report 结束，再 sweep；
       期间新 create 阻塞在共享门上。RemoveAll 不释放 session，因此不需要
       等外来 pin，滞后的 remove 会在拿到共享门后看到 retired 并返回
       NOT_FOUND。 */
    AcquireSRWLockExclusive(&session->LifecycleLock);

    AkSessionSnapshotTransport(session, &snapshot);
    if (!snapshot.TransportReady || (snapshot.SessionId == 0ull) ||
        (snapshot.ControlFile == NULL) || (snapshot.ControlFile == INVALID_HANDLE_VALUE)) {
        ReleaseSRWLockExclusive(&session->LifecycleLock);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    status = AkSessionRemoveAllDisksWithRetry(
        session,
        snapshot.ControlFile,
        snapshot.SessionId,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        /* 驱动侧没说成功，本地链表保持原样：下次还能按真实状态重试。 */
        AkSessionRecordCommandFailure(session, status);
        ReleaseSRWLockExclusive(&session->LifecycleLock);
        return status;
    }

    /* 驱动侧已经清空。独占门内 create/remove 都被挡住，链表稳定；逐盘走
       与 AkDiskRemove 相同的 teardown，然后 retire。teardown 没有失败返回：
       worker 停不下来时它不返回，因此不会出现“部分盘留在链表里、调用方拿到
       超时”的状态。 */
    AkSessionSweepDisksLocked(session, AK_STATUS_SUCCESS);

    ReleaseSRWLockExclusive(&session->LifecycleLock);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionRemoveAllDisks(AK_SESSION* session_handle)
{
    AK_SESSION_ENTRY* session_entry;
    AK_STATUS status;

    if (session_handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkSessionLookupPin(session_handle, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkSessionRemoveAllDisksObject(session_entry->Object);
    AkSessionReleaseEntry(session_entry);
    return status;
}

AK_STATUS AkSessionQueryState(
    AK_SESSION* session_handle,
    AK_SESSION_STATE* out_state)
{
    AK_SESSION_ENTRY* session_entry;
    AK_STATUS status;

    if ((session_handle == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkSessionLookupPin(session_handle, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockShared(&session_entry->Object->Lock);
    *out_state = session_entry->Object->State;
    ReleaseSRWLockShared(&session_entry->Object->Lock);

    AkSessionReleaseEntry(session_entry);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionQueryStats(
    AK_SESSION* session_handle,
    AK_SESSION_STATS* out_stats)
{
    AK_SESSION_ENTRY* session_entry;
    AK_STATUS status;

    if ((session_handle == NULL) || (out_stats == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkSessionLookupPin(session_handle, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockShared(&session_entry->Object->Lock);
    *out_stats = session_entry->Object->Stats;
    ReleaseSRWLockShared(&session_entry->Object->Lock);

    AkSessionReleaseEntry(session_entry);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionAcquireTransport(
    AK_SESSION* session,
    HANDLE* out_control_file,
    UINT64* out_session_id)
{
    if ((session == NULL) || (out_control_file == NULL) || (out_session_id == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&session->Lock);
    if (!session->State.TransportReady || (session->ControlFile == NULL) ||
        (session->ControlFile == INVALID_HANDLE_VALUE) || (session->State.SessionId == 0ull)) {
        ReleaseSRWLockShared(&session->Lock);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    *out_control_file = session->ControlFile;
    *out_session_id = session->State.SessionId;
    ReleaseSRWLockShared(&session->Lock);
    return AK_STATUS_SUCCESS;
}

BOOLEAN AkSessionIsTransportAvailable(
    AK_SESSION* session)
{
    BOOLEAN available;

    if (session == NULL) {
        return FALSE;
    }

    AcquireSRWLockShared(&session->Lock);
    available = (BOOLEAN)(
        session->State.TransportReady &&
        (session->ControlFile != NULL) &&
        (session->ControlFile != INVALID_HANDLE_VALUE) &&
        (session->State.SessionId != 0ull) &&
        (session->State.Lifecycle != AkStateClosing) &&
        (session->State.Lifecycle != AkStateClosed));
    ReleaseSRWLockShared(&session->Lock);
    return available;
}

UINT64 AkSessionAllocateTxId(
    AK_SESSION* session)
{
    UINT64 tx_id;

    if (session == NULL) {
        return 0ull;
    }

    AcquireSRWLockExclusive(&session->Lock);
    tx_id = session->NextTxId;
    session->NextTxId += 1ull;
    if (session->NextTxId == 0ull) {
        session->NextTxId = 1ull;
    }
    ReleaseSRWLockExclusive(&session->Lock);

    if (tx_id == 0ull) {
        return 1ull;
    }

    return tx_id;
}

AK_STATUS AkSessionRegisterDiskEntry(
    AK_SESSION* session,
    AK_DISK_ENTRY* entry,
    UINT64* out_runtime_id)
{
    UINT64 runtime_id;

    if ((session == NULL) || (entry == NULL) || (entry->Object == NULL) ||
        (out_runtime_id == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&session->Lock);

    if (session->State.Lifecycle != AkStateRunning) {
        ReleaseSRWLockExclusive(&session->Lock);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    if (AkSessionDiskTargetExistsLocked(session, entry->Object->Params.TargetId)) {
        ReleaseSRWLockExclusive(&session->Lock);
        return AK_STATUS_ALREADY_EXISTS;
    }

    runtime_id = session->NextDiskRuntimeId;
    session->NextDiskRuntimeId += 1ull;

    entry->SessionNext = session->DiskListHead;
    session->DiskListHead = entry;
    entry->Object->State.DiskRuntimeId = runtime_id;
    entry->Object->State.TargetId = entry->Object->Params.TargetId;
    session->State.DiskCount += 1u;

    ReleaseSRWLockExclusive(&session->Lock);

    *out_runtime_id = runtime_id;
    return AK_STATUS_SUCCESS;
}

void AkSessionUnregisterDiskEntry(
    AK_SESSION* session,
    AK_DISK_ENTRY* entry)
{
    AK_DISK_ENTRY** link;

    if ((session == NULL) || (entry == NULL)) {
        return;
    }

    AcquireSRWLockExclusive(&session->Lock);

    link = &session->DiskListHead;
    while (*link != NULL) {
        if (*link == entry) {
            *link = entry->SessionNext;
            if (session->State.DiskCount > 0u) {
                session->State.DiskCount -= 1u;
            }
            break;
        }

        link = &(*link)->SessionNext;
    }

    entry->SessionNext = NULL;
    ReleaseSRWLockExclusive(&session->Lock);
}
