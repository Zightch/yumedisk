#include "session/session.h"

#include "disk/disk.h"
#include "event/event.h"

static void AkSessionSetFieldError(
    AK_SESSION* session,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&session->SnapshotLock);
    session->LastError = status;
    ReleaseSRWLockExclusive(&session->SnapshotLock);
}

void AkSessionRecordCommandFailure(
    AK_SESSION* session,
    AK_STATUS status)
{
    if (session == NULL) {
        return;
    }

    (void)InterlockedIncrement64(&session->CommandFailures);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionSetFieldError(session, status);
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
        AkSessionSetFieldError(session, status);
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
    if (previous == AkStateRunning) {
        AK_SESSION_NOTICE notice;

        (void)memset(&notice, 0, sizeof(notice));
        notice.Type = AkSessionNoticeBroken;
        notice.Status = status;
        /* Best effort: if the notice queue is the full one, there is nothing
           more to deliver. Do not recurse through AkSessionQueueNotice. */
        (void)AkNoticeQueuePush(&session->Notices, &notice);
    }

    AcquireSRWLockExclusive(&session->TransportLock);
    AkAtomicSet(&session->TransportReady, 0);
    ReleaseSRWLockExclusive(&session->TransportLock);
    AkSessionSetFieldError(session, status);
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

    AcquireSRWLockShared(&session->TransportLock);
    if ((AkAtomicRead(&session->TransportReady) == 0) ||
        (session->ControlFile == NULL) ||
        (session->ControlFile == INVALID_HANDLE_VALUE)) {
        ReleaseSRWLockShared(&session->TransportLock);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    *out_file = session->ControlFile;
    *out_session_id = session->SessionId;
    ReleaseSRWLockShared(&session->TransportLock);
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

void AkSessionQueueNotice(
    AK_SESSION* session,
    const AK_SESSION_NOTICE* notice)
{
    AK_STATUS status;

    if ((session == NULL) || (notice == NULL)) {
        return;
    }

    status = AkNoticeQueuePush(&session->Notices, notice);
    if ((status != AK_STATUS_SUCCESS) &&
        (notice->Type != AkSessionNoticeBroken)) {
        AkSessionSetBroken(session, status);
    }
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
            UINT32 move;

            for (move = index + 1u; move < session->DiskCount; ++move) {
                session->Disks[move - 1u] = session->Disks[move];
            }
            session->DiskCount -= 1u;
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
        AK_DISK* disk;

        disk = session->Disks[index];
        if ((disk != NULL) &&
            (disk->Handle == disk_handle)) {
            LONG state;

            state = AkAtomicRead(&disk->Lifecycle);
            /* Starting 也要返回：建盘发布前到达的事件不能在这里丢，由磁盘
               按发布锁缓存，DiskOnline 之后再交付。 */
            if ((state == AkStateStarting) ||
                (state == AkStateRunning) ||
                (state == AkStateBroken) ||
                (state == AkStateRemoving)) {
                AkObjectAddRef(&disk->Header);
                found = disk;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&session->DisksLock);
    return found;
}

AK_STATUS AkSessionSnapshotDisksInto(
    AK_SESSION* session,
    AK_DISK** disks,
    UINT32 capacity,
    UINT32* out_count)
{
    UINT32 index;

    if ((session == NULL) || (disks == NULL) || (out_count == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    *out_count = 0u;

    AcquireSRWLockExclusive(&session->DisksLock);
    if (session->DiskCount > capacity) {
        ReleaseSRWLockExclusive(&session->DisksLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (index = 0u; index < session->DiskCount; ++index) {
        disks[index] = session->Disks[index];
        AkObjectAddRef(&disks[index]->Header);
    }
    *out_count = session->DiskCount;
    ReleaseSRWLockExclusive(&session->DisksLock);
    return AK_STATUS_SUCCESS;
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

AK_STATUS AkSessionSendRemoveAll(
    AK_SESSION* session,
    ULONG flags,
    BOOLEAN terminal_when_unavailable)
{
    UINT32 attempt;

    if (session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    attempt = 0u;
    for (;;) {
        HANDLE file;
        UINT64 session_id;
        AK_STATUS status;

        status = AkSessionGetTransport(session, &file, &session_id);
        if (status != AK_STATUS_SUCCESS) {
            return terminal_when_unavailable ? AK_STATUS_SUCCESS : status;
        }

        status = AkProtocolRemoveAllDisks(file, session_id, flags);
        if ((status == AK_STATUS_SUCCESS) || (status == AK_STATUS_NOT_FOUND)) {
            return AK_STATUS_SUCCESS;
        }

        AkSessionRecordCommandFailure(session, status);
        if ((status == AK_STATUS_DELETE_PENDING) &&
            (AkAtomicRead(&session->Lifecycle) != AkStateRunning)) {
            return AK_STATUS_SUCCESS;
        }

        if (terminal_when_unavailable) {
            HANDLE retry_file;
            UINT64 retry_session_id;

            if (AkSessionGetTransport(session, &retry_file, &retry_session_id) !=
                AK_STATUS_SUCCESS) {
                return AK_STATUS_SUCCESS;
            }
        }

        if (!AkStatusIsRetryable(status)) {
            return status;
        }

        attempt += 1u;
        AkDelayMs(AK_CONTROL_RETRY_DELAY_MS * ((attempt > 10u) ? 10u : attempt));
    }
}

BOOLEAN AkSessionBeginClose(
    AK_SESSION* session)
{
    LONG state;
    AK_DISK* disks[AK_MAX_DISKS];
    UINT32 disk_count;
    UINT32 index;

    if (session == NULL) {
        return FALSE;
    }

    state = AkAtomicRead(&session->Lifecycle);
    for (;;) {
        if ((state != AkStateRunning) && (state != AkStateBroken)) {
            return FALSE;
        }
        if (AkAtomicCas(&session->Lifecycle, AkStateClosing, state) == state) {
            break;
        }
        state = AkAtomicRead(&session->Lifecycle);
    }

    AcquireSRWLockExclusive(&session->LifecycleLock);

    AkAtomicSet(&session->Stopping, 1);
    SetEvent(session->StopEvent);

    if (session->HeartbeatThread != NULL) {
        (void)WaitForSingleObject(session->HeartbeatThread, INFINITE);
        CloseHandle(session->HeartbeatThread);
        session->HeartbeatThread = NULL;
    }
    session->HeartbeatRunning = 0;

    (void)AkSessionSendRemoveAll(
        session,
        YUMEDISK_SESSION_CLOSE_FLAG,
        TRUE);

    if (session->EventThread != NULL) {
        (void)WaitForSingleObject(session->EventThread, INFINITE);
        CloseHandle(session->EventThread);
        session->EventThread = NULL;
    }

    disk_count = 0u;
    if (AkSessionSnapshotDisksInto(
            session,
            disks,
            AK_MAX_DISKS,
            &disk_count) == AK_STATUS_SUCCESS) {
        for (index = 0u; index < disk_count; ++index) {
            AkDiskTeardownSession(session, disks[index]);
            AkObjectRelease(&disks[index]->Header);
        }
    }

    ReleaseSRWLockExclusive(&session->LifecycleLock);
    return TRUE;
}

void AkSessionMarkClosed(
    AK_SESSION* session)
{
    if (session == NULL) {
        return;
    }

    (void)AkAtomicCas(&session->Lifecycle, AkStateClosed, AkStateClosing);
    session->HeartbeatRunning = 0;
    AcquireSRWLockExclusive(&session->TransportLock);
    AkAtomicSet(&session->TransportReady, 0);
    ReleaseSRWLockExclusive(&session->TransportLock);
    AkResponseQueueClose(&session->Responses);
    AkNoticeQueueClose(&session->Notices);
}

void AkSessionDestroy(
    AK_OBJECT_HEADER* object)
{
    AK_SESSION* session;

    if (object == NULL) {
        return;
    }

    session = (AK_SESSION*)object;
    if (session->HeartbeatThread != NULL) {
        CloseHandle(session->HeartbeatThread);
        session->HeartbeatThread = NULL;
    }
    if (session->EventThread != NULL) {
        CloseHandle(session->EventThread);
        session->EventThread = NULL;
    }
    if ((session->ControlFile != NULL) &&
        (session->ControlFile != INVALID_HANDLE_VALUE)) {
        CloseHandle(session->ControlFile);
        session->ControlFile = INVALID_HANDLE_VALUE;
    }
    if (session->StopEvent != NULL) {
        CloseHandle(session->StopEvent);
        session->StopEvent = NULL;
    }

    AkResponseQueueDestroy(&session->Responses);
    AkNoticeQueueDestroy(&session->Notices);
    AkFree(session);
}

DWORD WINAPI AkSessionHeartbeatThreadProc(
    LPVOID context)
{
    AK_SESSION* session;

    session = (AK_SESSION*)context;
    if (session == NULL) {
        return 0u;
    }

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
    AkObjectRelease(&session->Header);
    return 0u;
}

AK_STATUS AkSessionCreate(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session)
{
    AK_SESSION* session;
    AK_STATUS status;
    YUMEDISK_KMDF_INFO kmdf_info;
    UINT64 session_id;
    HANDLE control_file;

    if ((params == NULL) || (out_session == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_session = NULL;
    if ((params->InitialResponseQueueCapacity == 0u) ||
        (params->InitialSessionNoticeQueueCapacity == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    session = (AK_SESSION*)AkAllocZero(sizeof(*session));
    if (session == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    session->Header.RefCount = 1;
    session->Header.Type = (UINT32)AkObjectTypeSession;
    session->Header.Destroy = AkSessionDestroy;
    session->ControlFile = INVALID_HANDLE_VALUE;
    session->LogFn = params->LogFn;
    session->LogCtx = params->LogCtx;
    InitializeSRWLock(&session->LifecycleLock);
    InitializeSRWLock(&session->SnapshotLock);
    InitializeSRWLock(&session->TransportLock);
    InitializeSRWLock(&session->DisksLock);
    AkAtomicSet(&session->Lifecycle, AkStateStarting);
    session->NextTxId = 0;

    session->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (session->StopEvent == NULL) {
        AkSessionDestroy(&session->Header);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    status = AkResponseQueueInitialize(
        &session->Responses,
        params->InitialResponseQueueCapacity);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionDestroy(&session->Header);
        return status;
    }

    status = AkNoticeQueueInitialize(
        &session->Notices,
        params->InitialSessionNoticeQueueCapacity);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionDestroy(&session->Header);
        return status;
    }

    status = AkProtocolOpenControlDevice(&control_file);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionDestroy(&session->Header);
        return status;
    }

    session->ControlFile = control_file;
    (void)memset(&kmdf_info, 0, sizeof(kmdf_info));
    session_id = 0ull;

    status = AkProtocolQueryKmdfInfo(control_file, &kmdf_info, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionDestroy(&session->Header);
        return status;
    }

    session->SessionId = session_id;
    session->KmdfVersionBe = kmdf_info.VersionBe;

    if (kmdf_info.VersionBe != AK_VERSION_BE) {
        AkLogWrite(
            session->LogFn,
            session->LogCtx,
            AK_LOG_ERROR,
            "AppKernel version mismatch: app=0x%08lx kmdf=0x%08lx",
            (unsigned long)AK_VERSION_BE,
            (unsigned long)kmdf_info.VersionBe);
        AkSessionDestroy(&session->Header);
        return AK_STATUS_NOT_SUPPORTED;
    }

    status = AkProtocolSendHeartbeat(control_file, session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkSessionDestroy(&session->Header);
        return status;
    }
    (void)InterlockedIncrement64(&session->HeartbeatSent);

    AcquireSRWLockExclusive(&session->TransportLock);
    AkAtomicSet(&session->TransportReady, 1);
    ReleaseSRWLockExclusive(&session->TransportLock);

    AkAtomicSet(&session->Lifecycle, AkStateRunning);
    AkAtomicSet(&session->HeartbeatRunning, 1);

    AkObjectAddRef(&session->Header);
    session->HeartbeatThread = CreateThread(
        NULL,
        0u,
        AkSessionHeartbeatThreadProc,
        session,
        0u,
        NULL);
    if (session->HeartbeatThread == NULL) {
        AkObjectRelease(&session->Header);
        AkAtomicSet(&session->HeartbeatRunning, 0);
        AkSessionDestroy(&session->Header);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AkObjectAddRef(&session->Header);
    session->EventThread = CreateThread(
        NULL,
        0u,
        AkSessionEventThreadProc,
        session,
        0u,
        NULL);
    if (session->EventThread == NULL) {
        AkObjectRelease(&session->Header);
        AkAtomicSet(&session->Stopping, 1);
        SetEvent(session->StopEvent);
        (void)WaitForSingleObject(session->HeartbeatThread, INFINITE);
        CloseHandle(session->HeartbeatThread);
        session->HeartbeatThread = NULL;
        AkSessionDestroy(&session->Header);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    *out_session = session;
    return AK_STATUS_SUCCESS;
}
