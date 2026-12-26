#include "disk/disk.h"
#include "handle/handle.h"
#include "session/session.h"

static AK_HANDLE_ENTRY g_SessionEntries[AK_MAX_SESSIONS];
static AK_HANDLE_ENTRY g_DiskEntries[AK_MAX_DISKS];
static AK_HANDLE_TABLE g_Sessions = AK_HANDLE_TABLE_INIT(g_SessionEntries, AkObjectTypeSession);
static AK_HANDLE_TABLE g_Disks = AK_HANDLE_TABLE_INIT(g_DiskEntries, AkObjectTypeDisk);

static AK_STATUS AkLookupSession(AK_SESSION_HANDLE handle, AK_SESSION** out_session)
{
    return AkHandleLookup(&g_Sessions, handle, (AK_OBJECT_HEADER**)out_session);
}

static AK_STATUS AkLookupDisk(AK_DISK_HANDLE handle, AK_DISK** out_disk)
{
    return AkHandleLookup(&g_Disks, handle, (AK_OBJECT_HEADER**)out_disk);
}

AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION_HANDLE* out_session)
{
    if (out_session != NULL) {
        *out_session = 0u;
    }
    if ((params == NULL) || (out_session == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AkConfigureProbe();
    return AkSessionOpen(params, &g_Sessions, &g_Disks, out_session);
}

VOID AK_CALL AkClose(AK_SESSION_HANDLE session_handle)
{
    AK_SESSION* session;

    if (AkLookupSession(session_handle, &session) == AK_STATUS_SUCCESS) {
        AkSessionClose(session, &g_Sessions, session_handle);
    }
}

AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION_HANDLE session_handle)
{
    AK_SESSION* session;
    AK_STATUS status;

    status = AkLookupSession(session_handle, &session);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkSessionRemoveAll(session);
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
    if (state == AkStateRunning) {
        status = AkDiskCreate(session, params, disk_ops, disk_ctx, out_disk);
    } else {
        status = (state == AkStateClosing || state == AkStateClosed)
            ? AK_STATUS_NOT_FOUND : AK_STATUS_DEVICE_NOT_READY;
    }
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

    session = disk->Session;
    if (AkAtomicRead(&disk->Lifecycle) != AkStateRunning) {
        AkObjectRelease(&disk->Header);
        return AK_STATUS_DEVICE_NOT_READY;
    }

    status = AkSessionGetTransport(session, &file, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolNotifyDataChanged(
            file,
            session_id,
            disk->Handle);
    }
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
    }

    AkObjectRelease(&disk->Header);
    return status;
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
    out_state->Lifecycle = (AK_LIFECYCLE_STATE)AkAtomicRead(&session->Lifecycle);
    out_state->SessionId = session->SessionId;
    out_state->HeartbeatRunning =
        (AkAtomicRead(&session->HeartbeatRunning) != 0) ? TRUE : FALSE;
    out_state->TransportReady =
        (AkAtomicRead(&session->TransportReady) != 0) ? TRUE : FALSE;
    out_state->AppKernelVersionBe = AK_VERSION_BE;
    out_state->KmdfVersionBe = session->KmdfVersionBe;
    out_state->KmdfMaxDisks = session->KmdfMaxDisks;
    out_state->LastError = AkAtomicRead(&session->LastError);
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
    out_stats->HeartbeatSent = AkAtomicRead64(&session->HeartbeatSent);
    out_stats->CommandFailures = AkAtomicRead64(&session->CommandFailures);
    out_stats->ProtocolFailures = AkAtomicRead64(&session->ProtocolFailures);

    AkQueueStats(&session->Responses.State, &out_stats->ResponsesQueued, &out_stats->ResponsesDropped);
    AkQueueStats(&session->Notices.State, &out_stats->SessionNoticesQueued, &out_stats->SessionNoticesDropped);

    AkObjectRelease(&session->Header);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions)
{
    HANDLE file;
    AK_STATUS status;
    YUMEDISK_KMDF_INFO kmdf_info;

    if (out_versions == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(out_versions, 0, sizeof(*out_versions));
    out_versions->AppKernelVersionBe = AK_VERSION_BE;

    status = AkProtocolOpenControlDevice(&file);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(&kmdf_info, 0, sizeof(kmdf_info));

    UINT64 session_id = 0;
    status = AkProtocolQueryKmdfInfo(file, &kmdf_info, &session_id);
    if (status == AK_STATUS_SUCCESS) {
        out_versions->KmdfVersionBe = kmdf_info.VersionBe;
        out_versions->KmdfMaxDisks = kmdf_info.MaxDisks;
        /* Retire the empty probe before a caller immediately opens a session.
           Never send a protocol-specific close to an incompatible driver. */
        if (kmdf_info.VersionBe == AK_VERSION_BE) {
            (void)AkProtocolSweep(file, session_id, YumeDiskCommandCloseSession);
        }
    }

    CloseHandle(file);
    return status;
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
    AK_STATUS status = AkWaitResponse(session_handle, 0u, out_response);
    return (status == AK_STATUS_TIMEOUT) ? AK_STATUS_NO_MORE_ENTRIES : status;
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
    AK_STATUS status = AkWaitSessionNotice(session_handle, 0u, out_notice);
    return (status == AK_STATUS_TIMEOUT) ? AK_STATUS_NO_MORE_ENTRIES : status;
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
    out_state->DiskRuntimeId = disk->DiskRuntimeId;
    out_state->LastError = AkAtomicRead(&disk->LastError);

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

    /* SDK 保留的 ACK 字段恒为零。 */
    (void)memset(out_stats, 0, sizeof(*out_stats));
    out_stats->ReadSlotPosts = AkAtomicRead64(&disk->Stats.ReadSlotPosts);
    out_stats->ReadSlotCompletions = AkAtomicRead64(&disk->Stats.ReadSlotCompletions);
    out_stats->WriteSlotPosts = AkAtomicRead64(&disk->Stats.WriteSlotPosts);
    out_stats->WriteSlotCompletions = AkAtomicRead64(&disk->Stats.WriteSlotCompletions);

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
    out_state->DiskHandle = disk->Handle;
    out_state->ClientToken = disk->Params.ClientToken;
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
