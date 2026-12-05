#include "appkernel.h"

#include "disk/disk.h"
#include "event/event.h"
#include "protocol/protocol.h"
#include "session/session.h"

AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session)
{
    return AkSessionOpen(params, out_session);
}

VOID AK_CALL AkClose(
    AK_SESSION* session)
{
    AkSessionClose(session);
}

AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION* session)
{
    return AkSessionRemoveAllDisks(session);
}

AK_STATUS AK_CALL AkQuerySessionState(
    AK_SESSION* session,
    AK_SESSION_STATE* out_state)
{
    return AkSessionQueryState(session, out_state);
}

AK_STATUS AK_CALL AkQuerySessionStats(
    AK_SESSION* session,
    AK_SESSION_STATS* out_stats)
{
    return AkSessionQueryStats(session, out_stats);
}

AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions)
{
    HANDLE control_file;
    YUMEDISK_KMDF_INFO kmdf_info;
    YUMEDISK_SCSI_INFO scsi_info;
    AK_STATUS status;
    AK_STATUS result;

    if (out_versions == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    out_versions->AppKernelVersionBe = AK_VERSION_BE;
    out_versions->KmdfVersionBe = 0u;
    out_versions->ScsiVersionBe = 0u;

    status = AkProtocolOpenControlDevice(&control_file);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    result = AK_STATUS_SUCCESS;

    status = AkProtocolQueryKmdfInfo(control_file, &kmdf_info, NULL);
    if (status == AK_STATUS_SUCCESS) {
        out_versions->KmdfVersionBe = kmdf_info.VersionBe;
    } else {
        result = status;
    }

    status = AkProtocolQueryScsiInfo(control_file, &scsi_info);
    if (status == AK_STATUS_SUCCESS) {
        out_versions->ScsiVersionBe = scsi_info.VersionBe;
    } else if (result == AK_STATUS_SUCCESS) {
        result = status;
    }

    (void)CloseHandle(control_file);
    return result;
}

AK_STATUS AK_CALL AkWaitResponse(
    AK_SESSION* session,
    DWORD timeout_ms,
    AK_RESPONSE* out_response)
{
    return AkResponseWait(session, timeout_ms, out_response);
}

AK_STATUS AK_CALL AkPollResponse(
    AK_SESSION* session,
    AK_RESPONSE* out_response)
{
    return AkResponsePoll(session, out_response);
}

AK_STATUS AK_CALL AkWaitSessionNotice(
    AK_SESSION* session,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice)
{
    return AkSessionNoticeWait(session, timeout_ms, out_notice);
}

AK_STATUS AK_CALL AkPollSessionNotice(
    AK_SESSION* session,
    AK_SESSION_NOTICE* out_notice)
{
    return AkSessionNoticePoll(session, out_notice);
}

AK_STATUS AK_CALL AkCreateDisk(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk)
{
    return AkDiskCreate(session, params, disk_ops, disk_ctx, out_disk);
}

AK_STATUS AK_CALL AkRemoveDisk(
    AK_DISK* disk)
{
    return AkDiskRemove(disk);
}

AK_STATUS AK_CALL AkNotifyDiskDataChanged(
    AK_DISK* disk)
{
    return AkDiskNotifyDataChanged(disk);
}

AK_STATUS AK_CALL AkReportStagingAdopted(
    AK_DISK* disk,
    INT32 status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt)
{
    return AkDiskReportStagingAdopted(
        disk,
        (LONG)status,
        adopted_count,
        remaining_count,
        attempt);
}

AK_STATUS AK_CALL AkQueryDiskState(
    AK_DISK* disk,
    AK_DISK_STATE* out_state)
{
    return AkDiskQueryState(disk, out_state);
}

AK_STATUS AK_CALL AkQueryDiskStats(
    AK_DISK* disk,
    AK_DISK_STATS* out_stats)
{
    return AkDiskQueryStats(disk, out_stats);
}

AK_STATUS AK_CALL AkQueryDiskWaitState(
    AK_DISK* disk,
    AK_DISK_WAIT_STATE* out_state)
{
    return AkDiskQueryWaitState(disk, out_state);
}
