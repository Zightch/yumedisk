#include "session/session.h"

#include "disk/disk.h"
#include "disk/handle/handle.h"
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

/* 调用方必须持有 LifecycleLock 独占门。这里只释放 session 自有资源；盘
   entry 已经由 sweep 逐个 teardown+retire，session 对象本身要等 pin 归还后
   由调用方 AkFree。 */
static void AkSessionDestroyLocked(
    AK_SESSION* session)
{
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

    /* 资源全部就绪后才把会话发布到句柄表；失败时对象尚未被任何宿主看到，
       直接销毁即可。 */
    status = AkSessionHandleCreate(session, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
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
