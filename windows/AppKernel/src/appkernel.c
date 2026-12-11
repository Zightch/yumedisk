#include "disk/disk.h"
#include "handle/handle.h"
#include "session/session.h"

static INIT_ONCE g_InitOnce = INIT_ONCE_STATIC_INIT;
static AK_HANDLE_TABLE g_Sessions;
static AK_HANDLE_TABLE g_Disks;
static AK_STATUS g_TableStatus = AK_STATUS_UNSUCCESSFUL;

static BOOL CALLBACK AkGlobalInitialize(
    PINIT_ONCE init_once,
    PVOID parameter,
    PVOID* context)
{
    AK_STATUS status;

    (void)init_once;
    (void)parameter;
    (void)context;

    status = AkHandleTableInitialize(
        &g_Sessions,
        AK_MAX_SESSIONS,
        AkObjectTypeSession);
    if (status == AK_STATUS_SUCCESS) {
        status = AkHandleTableInitialize(
            &g_Disks,
            AK_MAX_DISKS,
            AkObjectTypeDisk);
    }
    g_TableStatus = status;
    return TRUE;
}

static AK_STATUS AkEnsureGlobals(void)
{
    if (!InitOnceExecuteOnce(
            &g_InitOnce,
            AkGlobalInitialize,
            NULL,
            NULL)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    return g_TableStatus;
}

static AK_STATUS AkLookupSession(
    AK_SESSION_HANDLE handle,
    AK_SESSION** out_session)
{
    AK_STATUS status;

    if ((handle == 0u) || (out_session == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    *out_session = NULL;

    status = AkEnsureGlobals();
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    return AkHandleLookup(
        &g_Sessions,
        handle,
        AkObjectTypeSession,
        (AK_OBJECT_HEADER**)out_session);
}

static AK_STATUS AkLookupDisk(
    AK_DISK_HANDLE handle,
    AK_DISK** out_disk)
{
    AK_STATUS status;

    if ((handle == 0u) || (out_disk == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    *out_disk = NULL;

    status = AkEnsureGlobals();
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    return AkHandleLookup(
        &g_Disks,
        handle,
        AkObjectTypeDisk,
        (AK_OBJECT_HEADER**)out_disk);
}

static UINT64 AkReadStat64(
    const UINT64* value)
{
    return (UINT64)InterlockedCompareExchange64(
        (volatile LONG64*)value,
        0,
        0);
}

AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION_HANDLE* out_session)
{
    AK_SESSION* session;
    AK_STATUS status;
    UINT32 handle;

    if (out_session != NULL) {
        *out_session = 0u;
    }
    if ((params == NULL) || (out_session == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkEnsureGlobals();
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    {
        WCHAR probe_value[8];
        DWORD probe_length;
        BOOLEAN probe_on;

        probe_length = GetEnvironmentVariableW(
            L"YUMEDISK_AK_PROBE",
            probe_value,
            8u);
        probe_on = (probe_length > 0u) && (probe_value[0] != L'0');
        (void)AkAtomicSet(&g_AkProbeEnabled, probe_on ? 1 : 0);
    }

    session = NULL;
    status = AkSessionCreate(params, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    handle = 0u;
    status = AkHandleAllocate(&g_Sessions, &session->Header, &handle);
    if (status != AK_STATUS_SUCCESS) {
        (void)AkSessionBeginClose(session);
        AkSessionMarkClosed(session);
        AkObjectRelease(&session->Header);
        return status;
    }

    session->Handle = handle;
    session->HandleTable = &g_Disks;
    *out_session = handle;

    /* The table now owns one reference; drop the create-time reference. */
    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;
}

VOID AK_CALL AkClose(
    AK_SESSION_HANDLE session_handle)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (session_handle == 0u) {
        return;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return;
    }

    if (AkSessionBeginClose(session)) {
        AkHandleRetire(&g_Sessions, session->Handle, AkObjectTypeSession);
        AkSessionMarkClosed(session);

        /* Wait for every other pin (queries, waiters, blocked creators) to
           drain. The close owner's own pin is the one we keep. */
        while (AkAtomicRead(&session->Header.RefCount) > 1) {
            Sleep(1u);
        }
    }

    AkObjectRelease(&session->Header);
}

AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION_HANDLE session_handle)
{
    AK_SESSION* session;
    AK_DISK* disks[AK_MAX_DISKS];
    UINT32 disk_count;
    UINT32 index;
    AK_STATUS status;

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockExclusive(&session->LifecycleLock);
    if (AkAtomicRead(&session->Lifecycle) != AkStateRunning) {
        ReleaseSRWLockExclusive(&session->LifecycleLock);
        AkObjectRelease(&session->Header);
        return AK_STATUS_NOT_FOUND;
    }

    status = AkSessionSendRemoveAll(session, 0u, FALSE);
    if (status == AK_STATUS_SUCCESS) {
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
    }

    ReleaseSRWLockExclusive(&session->LifecycleLock);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkCreateDisk(
    AK_SESSION_HANDLE session_handle,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK_HANDLE* out_disk)
{
    AK_SESSION* session;
    AK_STATUS status;
    LONG state;

    if (out_disk != NULL) {
        *out_disk = 0u;
    }
    if ((params == NULL) || (disk_ops == NULL) || (out_disk == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockShared(&session->LifecycleLock);
    state = AkAtomicRead(&session->Lifecycle);
    if (state != AkStateRunning) {
        ReleaseSRWLockShared(&session->LifecycleLock);
        AkObjectRelease(&session->Header);
        return ((state == AkStateClosing) || (state == AkStateClosed))
            ? AK_STATUS_NOT_FOUND
            : AK_STATUS_DEVICE_NOT_READY;
    }

    status = AkDiskCreate(
        session,
        params,
        disk_ops,
        disk_ctx,
        &g_Disks,
        out_disk);

    ReleaseSRWLockShared(&session->LifecycleLock);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkRemoveDisk(
    AK_DISK_HANDLE disk_handle)
{
    AK_DISK* disk;
    AK_STATUS status;

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkDiskRemove(disk);
    AkObjectRelease(&disk->Header);
    return status;
}

AK_STATUS AK_CALL AkNotifyDiskDataChanged(
    AK_DISK_HANDLE disk_handle)
{
    AK_DISK* disk;
    AK_SESSION* session;
    AK_STATUS status;
    HANDLE file;
    UINT64 session_id;

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    session = AkDiskAcquireSession(disk);
    if ((session == NULL) ||
        (AkAtomicRead(&disk->Lifecycle) != AkStateRunning)) {
        if (session != NULL) {
            AkObjectRelease(&session->Header);
        }
        AkObjectRelease(&disk->Header);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    status = AkSessionGetTransport(session, &file, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolNotifyDataChanged(
            file,
            session_id,
            disk->Params.TargetId);
    }
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
    }

    AkObjectRelease(&session->Header);
    AkObjectRelease(&disk->Header);
    return status;
}

AK_STATUS AK_CALL AkDiskTakeStaging(
    AK_DISK_HANDLE disk_handle,
    AK_STAGING_TAKE* out)
{
    AK_DISK* disk;
    AK_STATUS status;

    if (out == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    (void)memset(out, 0, sizeof(*out));

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AkDiskStagingTake(disk, out);
    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQuerySessionState(
    AK_SESSION_HANDLE session_handle,
    AK_SESSION_STATE* out_state)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_state == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(out_state, 0, sizeof(*out_state));
    AcquireSRWLockShared(&session->SnapshotLock);
    out_state->Lifecycle = (AK_LIFECYCLE_STATE)AkAtomicRead(&session->Lifecycle);
    out_state->SessionId = session->SessionId;
    out_state->HeartbeatRunning =
        (AkAtomicRead(&session->HeartbeatRunning) != 0) ? TRUE : FALSE;
    out_state->TransportReady =
        (AkAtomicRead(&session->TransportReady) != 0) ? TRUE : FALSE;
    out_state->AppKernelVersionBe = AK_VERSION_BE;
    out_state->KmdfVersionBe = session->KmdfVersionBe;
    out_state->ScsiVersionBe = session->ScsiVersionBe;
    out_state->LastError = session->LastError;
    ReleaseSRWLockShared(&session->SnapshotLock);
    out_state->DiskCount = AkSessionDiskCount(session);

    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQuerySessionStats(
    AK_SESSION_HANDLE session_handle,
    AK_SESSION_STATS* out_stats)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_stats == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(out_stats, 0, sizeof(*out_stats));
    out_stats->HeartbeatSent =
        (UINT64)InterlockedCompareExchange64(&session->HeartbeatSent, 0, 0);
    out_stats->CommandFailures =
        (UINT64)InterlockedCompareExchange64(&session->CommandFailures, 0, 0);
    out_stats->ProtocolFailures =
        (UINT64)InterlockedCompareExchange64(&session->ProtocolFailures, 0, 0);

    EnterCriticalSection(&session->Responses.Lock);
    out_stats->ResponsesQueued = session->Responses.Queued;
    out_stats->ResponsesDropped = session->Responses.Dropped;
    LeaveCriticalSection(&session->Responses.Lock);

    EnterCriticalSection(&session->Notices.Lock);
    out_stats->SessionNoticesQueued = session->Notices.Queued;
    out_stats->SessionNoticesDropped = session->Notices.Dropped;
    LeaveCriticalSection(&session->Notices.Lock);

    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions)
{
    HANDLE file;
    AK_STATUS status;
    AK_STATUS first_error;
    YUMEDISK_KMDF_INFO kmdf_info;
    YUMEDISK_SCSI_INFO scsi_info;

    if (out_versions == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(out_versions, 0, sizeof(*out_versions));
    out_versions->AppKernelVersionBe = AK_VERSION_BE;

    status = AkProtocolOpenControlDevice(&file);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    first_error = AK_STATUS_SUCCESS;
    (void)memset(&kmdf_info, 0, sizeof(kmdf_info));
    (void)memset(&scsi_info, 0, sizeof(scsi_info));

    status = AkProtocolQueryKmdfInfo(file, &kmdf_info, NULL);
    if (status == AK_STATUS_SUCCESS) {
        out_versions->KmdfVersionBe = kmdf_info.VersionBe;
    } else {
        first_error = status;
    }

    status = AkProtocolQueryScsiInfo(file, &scsi_info);
    if (status == AK_STATUS_SUCCESS) {
        out_versions->ScsiVersionBe = scsi_info.VersionBe;
    } else if (first_error == AK_STATUS_SUCCESS) {
        first_error = status;
    }

    CloseHandle(file);
    return first_error;
}

AK_STATUS AK_CALL AkWaitResponse(
    AK_SESSION_HANDLE session_handle,
    DWORD timeout_ms,
    AK_RESPONSE* out_response)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_response == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkResponseQueueWait(
        &session->Responses,
        timeout_ms,
        out_response);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkPollResponse(
    AK_SESSION_HANDLE session_handle,
    AK_RESPONSE* out_response)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_response == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkResponseQueuePoll(&session->Responses, out_response);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkWaitSessionNotice(
    AK_SESSION_HANDLE session_handle,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_notice == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkNoticeQueueWait(
        &session->Notices,
        timeout_ms,
        out_notice);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkPollSessionNotice(
    AK_SESSION_HANDLE session_handle,
    AK_SESSION_NOTICE* out_notice)
{
    AK_SESSION* session;
    AK_STATUS status;

    if (out_notice == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkNoticeQueuePoll(&session->Notices, out_notice);
    AkObjectRelease(&session->Header);
    return status;
}

AK_STATUS AK_CALL AkQueryDiskState(
    AK_DISK_HANDLE disk_handle,
    AK_DISK_STATE* out_state)
{
    AK_DISK* disk;
    AK_STATUS status;

    if (out_state == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(out_state, 0, sizeof(*out_state));
    out_state->Lifecycle = (AK_LIFECYCLE_STATE)AkAtomicRead(&disk->Lifecycle);
    out_state->TargetId = disk->Params.TargetId;
    out_state->DiskRuntimeId = disk->DiskRuntimeId;
    out_state->ReadWorkersRunning =
        (AkAtomicRead(&disk->ReadPlaneStarted) != 0) &&
        (AkAtomicRead(&disk->StopRequested) == 0);
    out_state->WriteWorkersRunning =
        (AkAtomicRead(&disk->WritePlaneStarted) != 0) &&
        (AkAtomicRead(&disk->StopRequested) == 0);

    AcquireSRWLockShared(&disk->StateLock);
    out_state->LastError = disk->LastError;
    ReleaseSRWLockShared(&disk->StateLock);

    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQueryDiskStats(
    AK_DISK_HANDLE disk_handle,
    AK_DISK_STATS* out_stats)
{
    AK_DISK* disk;
    AK_STATUS status;

    if (out_stats == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    out_stats->ReadSlotPosts = AkReadStat64(&disk->Stats.ReadSlotPosts);
    out_stats->ReadSlotCompletions =
        AkReadStat64(&disk->Stats.ReadSlotCompletions);
    out_stats->ReadAckCommands = 0u;
    out_stats->WriteSlotPosts = AkReadStat64(&disk->Stats.WriteSlotPosts);
    out_stats->WriteSlotCompletions =
        AkReadStat64(&disk->Stats.WriteSlotCompletions);
    out_stats->WriteAckFlushes = 0u;
    out_stats->WriteAckRanges = 0u;
    out_stats->WriteAckRangeFailures = 0u;
    out_stats->FinalWriteCommitted =
        AkReadStat64(&disk->Stats.FinalWriteCommitted);
    out_stats->FinalWriteRejected =
        AkReadStat64(&disk->Stats.FinalWriteRejected);

    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQueryDiskWaitState(
    AK_DISK_HANDLE disk_handle,
    AK_DISK_WAIT_STATE* out_state)
{
    AK_DISK* disk;
    AK_STATUS status;
    UINT64 now;

    if (out_state == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkLookupDisk(disk_handle, &disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (!TryAcquireSRWLockShared(&disk->WaitLock)) {
        AkObjectRelease(&disk->Header);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    *out_state = disk->WaitState;
    out_state->HostCallbacksActive = AkDiskGateActive(disk);
    if (out_state->Stage == AkDiskWaitStageIdle) {
        out_state->StageElapsedMs = 0u;
    } else {
        now = AkTickMs();
        out_state->StageElapsedMs =
            (now >= out_state->StageStartTick)
                ? (now - out_state->StageStartTick)
                : 0ull;
    }
    ReleaseSRWLockShared(&disk->WaitLock);

    AkObjectRelease(&disk->Header);
    return AK_STATUS_SUCCESS;
}
