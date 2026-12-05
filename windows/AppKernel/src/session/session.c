#include "session/session.h"

#include "disk/disk.h"
#include "protocol/protocol.h"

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

/* 调用方必须持有 TeardownLock。会话对象本身不在这里释放：锁要等所有盘和
   控制句柄收完之后才能放，释放锁之后再 AkFree。 */
static void AkSessionDestroyLocked(
    AK_SESSION* session)
{
    AK_DISK* disk;
    AK_DISK* next_disk;

    /* 每个盘都要停到 worker 全部退出后才释放；停不下来时
       AkDiskDestroyDetached 不返回，所以这里不会出现“部分盘释放、部分盘
       保留、session 也留着”的中间态。 */
    disk = session->DiskListHead;
    while (disk != NULL) {
        next_disk = disk->SessionNext;
        /* 会话销毁也经过同一套停机路径；先标 SessionSweep，让探针在进入
           join 之前就能看到这是会话级清扫而不是单盘删除。 */
        AkDiskWaitEnter(disk, AkDiskWaitStageSessionSweep);
        /* AkDiskDestroy 会走正常注销，从链表里摘掉这块盘；不能先把
           SessionNext 置空，否则后续节点会从链表里丢掉。 */
        AkDiskDestroyDetached(disk);
        disk = next_disk;
    }

    session->DiskListHead = NULL;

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

static void AkSessionDestroy(
    AK_SESSION* session)
{
    if (session == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&session->TeardownLock);
    AkSessionDestroyLocked(session);
    ReleaseSRWLockExclusive(&session->TeardownLock);
    AkFree(session);
}

static BOOLEAN AkSessionDiskTargetExistsLocked(
    const AK_SESSION* session,
    UINT32 target_id)
{
    const AK_DISK* disk;

    disk = session->DiskListHead;
    while (disk != NULL) {
        if (disk->State.TargetId == target_id) {
            return TRUE;
        }

        disk = disk->SessionNext;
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
    InitializeSRWLock(&session->TeardownLock);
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

    *out_session = session;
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

void AkSessionClose(AK_SESSION* session)
{
    AK_SESSION_TRANSPORT_SNAPSHOT snapshot;
    AK_STATUS status;

    if (session == NULL) {
        return;
    }

    /* 受控关闭与单盘删除共用拆卸锁：先等在拆的盘收尾，再发 REMOVE_ALL、
       销毁本地盘。这样 sweep 不会释放另一个线程正在重试 REMOVE_DISK 的
       AK_DISK。 */
    AcquireSRWLockExclusive(&session->TeardownLock);

    AkSessionLog(session, 1, "AkClose: begin");

    AcquireSRWLockExclusive(&session->Lock);
    if (session->State.Lifecycle != AkStateClosed) {
        session->State.Lifecycle = AkStateClosing;
        session->State.LastError = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&session->Lock);

    if (session->StopEvent != NULL) {
        SetEvent(session->StopEvent);
    }

    if (session->HeartbeatThread != NULL) {
        (void)CancelSynchronousIo(session->HeartbeatThread);
        (void)WaitForSingleObject(session->HeartbeatThread, INFINITE);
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

    AcquireSRWLockExclusive(&session->Lock);
    session->State.TransportReady = FALSE;
    session->State.HeartbeatRunning = FALSE;
    session->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&session->Lock);

    AkSessionLog(session, 1, "AkClose: finish");
    AkSessionDestroyLocked(session);
    ReleaseSRWLockExclusive(&session->TeardownLock);
    AkFree(session);
}

AK_STATUS AkSessionRemoveAllDisks(AK_SESSION* session)
{
    AK_SESSION_TRANSPORT_SNAPSHOT snapshot;
    AK_DISK** disks;
    AK_DISK* disk;
    AK_STATUS status;
    UINT32 capacity;
    UINT32 count;
    UINT32 index;

    if (session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 与单盘删除、AkSessionDestroy 串行。 */
    AcquireSRWLockExclusive(&session->TeardownLock);

    AkSessionSnapshotTransport(session, &snapshot);
    if (!snapshot.TransportReady || (snapshot.SessionId == 0ull) ||
        (snapshot.ControlFile == NULL) || (snapshot.ControlFile == INVALID_HANDLE_VALUE)) {
        ReleaseSRWLockExclusive(&session->TeardownLock);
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
        ReleaseSRWLockExclusive(&session->TeardownLock);
        return status;
    }

    /* 驱动侧已经清空。按会话盘链表的快照逐个走与 AkDiskRemove 相同的 teardown，
       让 DiskListHead / DiskCount / 盘生命周期保持一致。锁只包住快照，拆除
       过程会取/放锁、join worker，不能持锁做。 */
    AcquireSRWLockShared(&session->Lock);
    capacity = session->State.DiskCount;
    ReleaseSRWLockShared(&session->Lock);

    if (capacity == 0u) {
        ReleaseSRWLockExclusive(&session->TeardownLock);
        return AK_STATUS_SUCCESS;
    }

    disks = (AK_DISK**)AkAllocZero((size_t)capacity * sizeof(*disks));
    if (disks == NULL) {
        AkSessionRecordCommandFailure(session, AK_STATUS_INSUFFICIENT_RESOURCES);
        ReleaseSRWLockExclusive(&session->TeardownLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AcquireSRWLockShared(&session->Lock);
    count = 0u;
    disk = session->DiskListHead;
    while ((disk != NULL) && (count < capacity)) {
        disks[count] = disk;
        count += 1u;
        disk = disk->SessionNext;
    }
    ReleaseSRWLockShared(&session->Lock);

    /* 驱动侧已经清空，本地链表逐块走同一条 teardown。teardown 没有失败
       返回：worker 停不下来时它不返回，因此不会出现“部分盘留在链表里、
       调用方拿到超时”的状态。 */
    for (index = 0u; index < count; ++index) {
        AkDiskTeardownWithStage(
            disks[index],
            AK_STATUS_SUCCESS,
            AkDiskWaitStageSessionSweep);
    }

    AkFree(disks);

    ReleaseSRWLockExclusive(&session->TeardownLock);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionQueryState(
    AK_SESSION* session,
    AK_SESSION_STATE* out_state)
{
    if ((session == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&session->Lock);
    *out_state = session->State;
    ReleaseSRWLockShared(&session->Lock);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkSessionQueryStats(
    AK_SESSION* session,
    AK_SESSION_STATS* out_stats)
{
    if ((session == NULL) || (out_stats == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&session->Lock);
    *out_stats = session->Stats;
    ReleaseSRWLockShared(&session->Lock);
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

AK_STATUS AkSessionRegisterDisk(
    AK_SESSION* session,
    AK_DISK* disk,
    UINT64* out_runtime_id)
{
    UINT64 runtime_id;

    if ((session == NULL) || (disk == NULL) || (out_runtime_id == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&session->Lock);

    if (session->State.Lifecycle != AkStateRunning) {
        ReleaseSRWLockExclusive(&session->Lock);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    if (AkSessionDiskTargetExistsLocked(session, disk->Params.TargetId)) {
        ReleaseSRWLockExclusive(&session->Lock);
        return AK_STATUS_ALREADY_EXISTS;
    }

    runtime_id = session->NextDiskRuntimeId;
    session->NextDiskRuntimeId += 1ull;

    disk->SessionNext = session->DiskListHead;
    session->DiskListHead = disk;
    disk->RegisteredInSession = TRUE;
    disk->State.DiskRuntimeId = runtime_id;
    disk->State.TargetId = disk->Params.TargetId;
    session->State.DiskCount += 1u;

    ReleaseSRWLockExclusive(&session->Lock);

    *out_runtime_id = runtime_id;
    return AK_STATUS_SUCCESS;
}

BOOLEAN AkSessionIsDiskRegistered(
    AK_SESSION* session,
    const AK_DISK* disk)
{
    const AK_DISK* current;
    BOOLEAN found;

    if ((session == NULL) || (disk == NULL)) {
        return FALSE;
    }

    found = FALSE;

    AcquireSRWLockShared(&session->Lock);
    current = session->DiskListHead;
    while (current != NULL) {
        if (current == disk) {
            found = TRUE;
            break;
        }

        current = current->SessionNext;
    }
    ReleaseSRWLockShared(&session->Lock);

    return found;
}

void AkSessionUnregisterDisk(
    AK_SESSION* session,
    AK_DISK* disk)
{
    AK_DISK** link;

    if ((session == NULL) || (disk == NULL)) {
        return;
    }

    AcquireSRWLockExclusive(&session->Lock);

    link = &session->DiskListHead;
    while (*link != NULL) {
        if (*link == disk) {
            *link = disk->SessionNext;
            disk->SessionNext = NULL;
            if (session->State.DiskCount > 0u) {
                session->State.DiskCount -= 1u;
            }
            break;
        }

        link = &(*link)->SessionNext;
    }

    disk->RegisteredInSession = FALSE;
    ReleaseSRWLockExclusive(&session->Lock);
}
