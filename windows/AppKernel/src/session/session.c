#include "session/session.h"

#include "disk/disk.h"
#include "event/event.h"

void AkSessionRecordCommandFailure(
    AK_SESSION* session,
    AK_STATUS status)
{
    if (session == NULL) {
        return;
    }

    (void)InterlockedIncrement64(&session->CommandFailures);
    if (status != AK_STATUS_SUCCESS) {
        AkAtomicSet(&session->LastError, status);
    }
}

void AkSessionRecordProtocolFailure(
    AK_SESSION* session,
    AK_STATUS status)
{
    if (session == NULL) {
        return;
    }

    (void)InterlockedIncrement64(&session->ProtocolFailures);
    if (status != AK_STATUS_SUCCESS) {
        AkAtomicSet(&session->LastError, status);
    }
}

void AkSessionSetBroken(
    AK_SESSION* session,
    AK_STATUS status)
{
    LONG previous;

    if (session == NULL) {
        return;
    }

    previous = AkAtomicCas(&session->Lifecycle, AkStateBroken, AkStateRunning);
    AkAtomicSet(&session->LastError, status);
    AkAtomicSet(&session->TransportReady, 0);
    if (previous == AkStateRunning) {
        AK_SESSION_NOTICE notice;

        (void)memset(&notice, 0, sizeof(notice));
        notice.Type = AkSessionNoticeBroken;
        notice.Status = status;
        /* A full notice queue cannot report its own overflow. */
        (void)AkNoticeQueuePush(&session->Notices, &notice);
    }
}

BOOLEAN AkSessionIsRunning(
    const AK_SESSION* session)
{
    return (session != NULL) &&
        (AkAtomicRead(&session->Lifecycle) == AkStateRunning);
}

AK_STATUS AkSessionGetTransport(
    AK_SESSION* session,
    HANDLE* out_file,
    UINT64* out_session_id)
{
    if ((session == NULL) || (out_file == NULL) || (out_session_id == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 调用方的会话引用或线程生命周期保证控制句柄有效。 */
    if (AkAtomicRead(&session->TransportReady) == 0) {
        return AK_STATUS_DEVICE_NOT_READY;
    }

    *out_file = session->ControlFile;
    *out_session_id = session->SessionId;
    return AK_STATUS_SUCCESS;
}

UINT64 AkSessionNextTxId(
    AK_SESSION* session)
{
    LONG64 value;

    for (;;) {
        value = InterlockedIncrement64(&session->NextTxId);
        if (value != 0) {
            return (UINT64)value;
        }
    }
}

void AkSessionQueueResponse(
    AK_SESSION* session,
    const AK_RESPONSE* response)
{
    AK_STATUS status;

    if ((session == NULL) || (response == NULL)) {
        return;
    }

    status = AkResponseQueuePush(&session->Responses, response);
    if (status != AK_STATUS_SUCCESS) {
        /* A lost lifecycle response leaves the host unable to trust any
           pending event id: the session is no longer usable. */
        AkSessionSetBroken(session, status);
    }
}

AK_STATUS AkSessionRegisterDisk(
    AK_SESSION* session,
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&session->DisksLock);

    if (session->DiskCount >= AK_MAX_DISKS) {
        ReleaseSRWLockExclusive(&session->DisksLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* 盘标识就是应用句柄（建盘前由句柄表分配），会话表只保存指针；
       事件和按盘请求都带句柄，查表按句柄匹配。 */
    session->Disks[session->DiskCount] = disk;
    session->DiskCount += 1u;
    ReleaseSRWLockExclusive(&session->DisksLock);
    return AK_STATUS_SUCCESS;
}

void AkSessionRemoveDisk(
    AK_SESSION* session,
    AK_DISK* disk)
{
    UINT32 index;

    if ((session == NULL) || (disk == NULL)) {
        return;
    }

    AcquireSRWLockExclusive(&session->DisksLock);
    for (index = 0u; index < session->DiskCount; ++index) {
        if (session->Disks[index] == disk) {
            session->DiskCount -= 1u;
            memmove(&session->Disks[index], &session->Disks[index + 1u],
                (session->DiskCount - index) * sizeof(session->Disks[0]));
            session->Disks[session->DiskCount] = NULL;
            break;
        }
    }
    ReleaseSRWLockExclusive(&session->DisksLock);
}

AK_DISK* AkSessionFindDiskByHandle(
    AK_SESSION* session,
    UINT32 disk_handle)
{
    AK_DISK* found;
    UINT32 index;

    if (session == NULL) {
        return NULL;
    }

    found = NULL;
    AcquireSRWLockShared(&session->DisksLock);
    for (index = 0u; index < session->DiskCount; ++index) {
        AK_DISK* disk = session->Disks[index];
        /* The list spans registration through teardown. Starting disks cache
           incoming events until DiskOnline has been queued. */
        if (disk->Handle == disk_handle) {
            AkObjectAddRef(&disk->Header);
            found = disk;
            break;
        }
    }
    ReleaseSRWLockShared(&session->DisksLock);
    return found;
}

static void AkSessionTeardownDisks(AK_SESSION* session)
{
    AK_DISK* disks[AK_MAX_DISKS];
    UINT32 count;
    UINT32 index;

    /* 拆盘会从会话表摘除自己，先在锁内固定快照的引用。 */
    AcquireSRWLockShared(&session->DisksLock);
    count = session->DiskCount;
    for (index = 0u; index < count; ++index) {
        disks[index] = session->Disks[index];
        AkObjectAddRef(&disks[index]->Header);
    }
    ReleaseSRWLockShared(&session->DisksLock);

    for (index = 0u; index < count; ++index) {
        AkDiskTeardownSession(disks[index]);
        AkObjectRelease(&disks[index]->Header);
    }
}

UINT32 AkSessionDiskCount(
    AK_SESSION* session)
{
    UINT32 count;

    if (session == NULL) {
        return 0u;
    }

    AcquireSRWLockShared(&session->DisksLock);
    count = session->DiskCount;
    ReleaseSRWLockShared(&session->DisksLock);
    return count;
}

static AK_STATUS AkSessionSendRemoveAll(AK_SESSION* session)
{
    UINT32 attempt = 0;
    while (AkSessionIsRunning(session)) {
        HANDLE file;
        UINT64 session_id;
        AK_STATUS status = AkSessionGetTransport(session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) return status;

        status = AkProtocolSweep(file, session_id, YumeDiskCommandRemoveAllDisks);
        if (status == AK_STATUS_SUCCESS || status == AK_STATUS_NOT_FOUND) return AK_STATUS_SUCCESS;
        AkSessionRecordCommandFailure(session, status);
        if (!AkStatusIsRetryable(status)) return status;
        if (!AkSessionIsRunning(session)) break;
        AkControlRetryDelay(++attempt);
    }
    return AK_STATUS_DELETE_PENDING;
}

AK_STATUS AkSessionRemoveAll(AK_SESSION* session)
{
    AK_STATUS status = AK_STATUS_NOT_FOUND;

    AcquireSRWLockExclusive(&session->LifecycleLock);
    if (AkSessionIsRunning(session)) {
        status = AkSessionSendRemoveAll(session);
        if (status == AK_STATUS_SUCCESS) {
            AkSessionTeardownDisks(session);
        }
    }
    ReleaseSRWLockExclusive(&session->LifecycleLock);
    return status;
}

static void AkSessionStopHeartbeat(AK_SESSION* session)
{
    AkAtomicSet(&session->Stopping, 1);
    SetEvent(session->StopEvent);
    AkJoinThread(&session->HeartbeatThread);
}

static void AkSessionFree(AK_SESSION* session)
{
    AkProtocolAsyncIoDestroy(&session->EventIo);
    AkProtocolMessageRelease(&session->EventRequest);
    AkCloseOwnedHandle(session->ControlFile);
    AkCloseOwnedHandle(session->StopEvent);
    AkFree(session);
}

/* The close owner owns the allocation until the last reference has returned.
   Publish the notification under the wait lock, never inspect a zero refcount
   while the releasing thread may still be accessing the session. */
static void AkSessionOnLastRelease(AK_OBJECT_HEADER* object)
{
    AK_SESSION* session = (AK_SESSION*)object;

    AcquireSRWLockExclusive(&session->LifecycleLock);
    session->ReferencesDrained = TRUE;
    WakeConditionVariable(&session->LifecycleCondition);
    ReleaseSRWLockExclusive(&session->LifecycleLock);
}

/* Only sampled when the host enables the probe. */
static double AkCloseTimestamp(void)
{
    LARGE_INTEGER count, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return (double)count.QuadPart * 1000.0 / (double)frequency.QuadPart;
}

void AkSessionClose(
    AK_SESSION* session,
    AK_HANDLE_TABLE* sessions,
    AK_SESSION_HANDLE handle)
{
    AK_LOG_FN log = session->LogFn;
    void* log_ctx = session->LogCtx;
    BOOLEAN probe = AkProbeEnabled() && log != NULL;
    double start = 0, heartbeat = 0, command = 0, gate = 0, workers = 0, refs = 0;
    AK_STATUS status;

    if (AkClaimTeardown(&session->Lifecycle, AkStateClosing) != AK_STATUS_SUCCESS) {
        AkObjectRelease(&session->Header);
        return;
    }

    /* Closing has stopped admission. Let KMDF wake any CREATE still
       holding the shared lock before waiting for its local rollback. */
    if (probe) start = AkCloseTimestamp();
    AkSessionStopHeartbeat(session);
    if (probe) heartbeat = AkCloseTimestamp();
    /* Even a broken session still owns its file. Send exactly once: a
       completed close can return a terminal teardown failure. Repeating
       it would just retrieve the same result. File cleanup is the fallback. */
    status = AkProtocolSweep(session->ControlFile, session->SessionId, YumeDiskCommandCloseSession);
    if (probe) command = AkCloseTimestamp();
    AcquireSRWLockExclusive(&session->LifecycleLock);
    if (probe) gate = AkCloseTimestamp();
    AkJoinThread(&session->EventThread);
    AkSessionTeardownDisks(session);
    ReleaseSRWLockExclusive(&session->LifecycleLock);

    if (probe) workers = AkCloseTimestamp();
    AkHandleRetire(sessions, handle);
    AkAtomicSet(&session->Lifecycle, AkStateClosed);
    AkAtomicSet(&session->TransportReady, 0);
    AkQueueClose(&session->Responses.State);
    AkQueueClose(&session->Notices.State);

    /* Blocked callers must be able to acquire LifecycleLock and drop their pins. */
    AkObjectRelease(&session->Header);
    AcquireSRWLockExclusive(&session->LifecycleLock);
    while (!session->ReferencesDrained) {
        (void)SleepConditionVariableSRW(
            &session->LifecycleCondition, &session->LifecycleLock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&session->LifecycleLock);
    if (probe) refs = AkCloseTimestamp();
    AkSessionFree(session);
    if (probe) {
        AkLogWrite(log, log_ctx, AK_LOG_INFO,
            "close status=%08lx heartbeat_ms=%.3f command_ms=%.3f gate_ms=%.3f workers_ms=%.3f refs_ms=%.3f file_ms=%.3f",
            (ULONG)status, heartbeat - start, command - heartbeat, gate - command,
            workers - gate, refs - workers, AkCloseTimestamp() - refs);
    }
}

static DWORD WINAPI AkSessionHeartbeatThreadProc(
    LPVOID context)
{
    AK_SESSION* session = (AK_SESSION*)context;

    while (AkAtomicRead(&session->Stopping) == 0) {
        DWORD wait_status;
        HANDLE file;
        UINT64 session_id;
        AK_STATUS status;

        wait_status = WaitForSingleObject(
            session->StopEvent,
            AK_HEARTBEAT_INTERVAL_MS);
        if (wait_status == WAIT_OBJECT_0) {
            break;
        }
        if (wait_status != WAIT_TIMEOUT) {
            AkSessionSetBroken(session, AkStatusFromWin32(GetLastError()));
            break;
        }
        if (AkAtomicRead(&session->Stopping) != 0) {
            break;
        }

        status = AkSessionGetTransport(session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            AkSessionSetBroken(session, status);
            break;
        }

        status = AkProtocolSendHeartbeat(file, session_id);
        if (status != AK_STATUS_SUCCESS) {
            AkSessionRecordCommandFailure(session, status);
            AkSessionSetBroken(session, status);
            break;
        }

        (void)InterlockedIncrement64(&session->HeartbeatSent);
    }

    AkAtomicSet(&session->HeartbeatRunning, 0);
    return 0u;
}

/* The event worker owns the first overlapped request. Publish the post
   result to the opener without waiting for a disk event. */
void AkSessionEventStarted(AK_SESSION* session, AK_STATUS status)
{
    AcquireSRWLockExclusive(&session->LifecycleLock);
    AkAtomicSet(&session->LastError, status);
    AkAtomicSet(&session->Lifecycle, status == AK_STATUS_SUCCESS ? AkStateRunning : AkStateBroken);
    WakeConditionVariable(&session->LifecycleCondition);
    ReleaseSRWLockExclusive(&session->LifecycleLock);
}

AK_STATUS AkSessionOpen(
    const AK_OPEN_PARAMS* params,
    AK_HANDLE_TABLE* sessions,
    AK_HANDLE_TABLE* disks,
    AK_SESSION_HANDLE* out_session)
{
    AK_SESSION* session;
    AK_STATUS status;
    YUMEDISK_KMDF_INFO kmdf_info = {0};

    *out_session = 0;
    if ((params->InitialResponseQueueCapacity == 0u) ||
        (params->InitialSessionNoticeQueueCapacity == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    session = (AK_SESSION*)AkAllocZero(sizeof(*session));
    if (session == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    session->DiskHandles = disks;
    session->ControlFile = INVALID_HANDLE_VALUE;
    session->LogFn = params->LogFn;
    session->LogCtx = params->LogCtx;
    InitializeSRWLock(&session->LifecycleLock);
    InitializeSRWLock(&session->DisksLock);
    AkAtomicSet(&session->Lifecycle, AkStateStarting);
    InitializeConditionVariable(&session->LifecycleCondition);

    session->StopEvent = AkCreateManualEvent();
    if (session->StopEvent == NULL) {
        status = AK_STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    AkQueueInitialize(&session->Responses.State);
    AkQueueInitialize(&session->Notices.State);

    status = AkProtocolOpenControlDevice(&session->ControlFile);
    if (status != AK_STATUS_SUCCESS) {
        DWORD error = GetLastError();
        if (status == AK_STATUS_DEVICE_BUSY) {
            AkLogWrite(session->LogFn, session->LogCtx, AK_LOG_ERROR,
                       "Session open failed: the control device is busy.");
        }
        AkSessionFree(session);
        SetLastError(error);
        return status;
    }

    status = AkProtocolQueryKmdfInfo(session->ControlFile, &kmdf_info, &session->SessionId);
    if (status != AK_STATUS_SUCCESS) {
        goto fail;
    }

    session->KmdfVersionBe = kmdf_info.VersionBe;
    session->KmdfMaxDisks = kmdf_info.MaxDisks;

    if (kmdf_info.VersionBe != AK_VERSION_BE) {
        AkLogWrite(
            session->LogFn,
            session->LogCtx,
            AK_LOG_ERROR,
            "AppKernel version mismatch: app=0x%08lx kmdf=0x%08lx",
            (unsigned long)AK_VERSION_BE,
            (unsigned long)kmdf_info.VersionBe);
        status = AK_STATUS_NOT_SUPPORTED;
        goto fail;
    }

    status = AkProtocolSendHeartbeat(session->ControlFile, session->SessionId);
    if (status != AK_STATUS_SUCCESS) {
        goto fail;
    }
    (void)InterlockedIncrement64(&session->HeartbeatSent);

    /* Complete local event-channel setup before publishing Running. */
    status = AkProtocolMessageAllocate((ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_BASE_SIZE,
                                       &session->EventRequest);
    if (status != AK_STATUS_SUCCESS) goto fail;
    status = AkProtocolAsyncIoInitialize(&session->EventIo);
    if (status != AK_STATUS_SUCCESS) goto fail;

    AkAtomicSet(&session->TransportReady, 1);
    session->EventThread = AkStartThread(AkSessionEventThreadProc, session);
    if (session->EventThread == NULL) {
        status = AK_STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }

    AcquireSRWLockExclusive(&session->LifecycleLock);
    while (AkAtomicRead(&session->Lifecycle) == AkStateStarting) {
        (void)SleepConditionVariableSRW(
            &session->LifecycleCondition, &session->LifecycleLock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&session->LifecycleLock);

    session->Header.RefCount = 1;
    session->Header.OnLastRelease = AkSessionOnLastRelease;
    AK_SESSION_HANDLE handle = 0;
    if (AkSessionIsRunning(session)) {
        AkAtomicSet(&session->HeartbeatRunning, 1);
        session->HeartbeatThread = AkStartThread(AkSessionHeartbeatThreadProc, session);
        status = session->HeartbeatThread != NULL
            ? AkHandleAllocate(sessions, &session->Header, &handle)
            : AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    if (status == AK_STATUS_SUCCESS && !AkSessionIsRunning(session)) {
        status = AkAtomicRead(&session->LastError);
        if (status == AK_STATUS_SUCCESS) status = AK_STATUS_DEVICE_NOT_READY;
    }
    if (status != AK_STATUS_SUCCESS) {
        AkSessionClose(session, sessions, handle);
        return status;
    }
    *out_session = handle;
    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;

fail:
    AkSessionFree(session);
    return status;
}
