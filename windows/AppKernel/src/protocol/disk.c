#include "protocol/protocol.h"

#include <string.h>

AK_STATUS AkProtocolCreateDisk(
    HANDLE file,
    UINT64 session_id,
    const AK_DISK_PARAMS* params,
    UINT32 disk_handle)
{
    AK_MESSAGE_BUFFER buffer;
    YUMEDISK_CREATE_DISK* payload;
    AK_STATUS status;
    UINT64 media_section;

    if (params == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((params->SectorSize == 0u) || (params->DiskSizeBytes == 0ull) ||
        ((params->DiskSizeBytes % params->SectorSize) != 0ull)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolMessageAllocate(
        YumeDiskCommandCreateDisk,
        (ULONG)sizeof(YUMEDISK_CREATE_DISK),
        (ULONG)sizeof(YUMEDISK_CREATE_DISK),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandCreateDisk,
        (ULONG)sizeof(YUMEDISK_CREATE_DISK),
        session_id,
        0ull,
        disk_handle,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    /* PageDelivery == 0 is the slot path: MediaSection is ignored even if the
       caller filled it in. */
    media_section = (params->PageDelivery != 0u) ? params->MediaSection : 0ull;

    payload = (YUMEDISK_CREATE_DISK*)buffer.Message->Payload;
    payload->SectorSize = params->SectorSize;
    payload->ReadOnly = (params->ReadOnly != 0u) ? 1u : 0u;
    payload->ReadSplitBytes = params->ReadSplitBytes;
    payload->Flags = (params->PageDelivery != 0u)
                         ? YUMEDISK_CREATE_DISK_FLAG_PAGE
                         : 0u;
    payload->SectorCount = params->DiskSizeBytes / params->SectorSize;
    payload->DiskSizeBytes = params->DiskSizeBytes;
    payload->MediaSection = media_section;
    (void)memcpy(
        payload->FriendlyName,
        params->FriendlyName,
        sizeof(payload->FriendlyName));
    payload->FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1u] = L'\0';

    status = AkProtocolSendShortCommand(file, &buffer);
    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolRemoveDisk(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    ULONG flags)
{
    AK_MESSAGE_BUFFER buffer;
    YUMEDISK_REMOVE_DISK* payload;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandRemoveDisk,
        (ULONG)sizeof(YUMEDISK_REMOVE_DISK),
        (ULONG)sizeof(YUMEDISK_REMOVE_DISK),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandRemoveDisk,
        (ULONG)sizeof(YUMEDISK_REMOVE_DISK),
        session_id,
        0ull,
        disk_handle,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    payload = (YUMEDISK_REMOVE_DISK*)buffer.Message->Payload;
    payload->DiskHandle = disk_handle;
    payload->Flags = flags;

    status = AkProtocolSendShortCommand(file, &buffer);
    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolNotifyDataChanged(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle)
{
    AK_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    if (disk_handle == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolMessageAllocate(
        YumeDiskCommandNotifyDataChanged,
        0u,
        0u,
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandNotifyDataChanged,
        0u,
        session_id,
        0ull,
        disk_handle,
        0u);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolSendShortCommand(file, &buffer);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolAdoptStagingAck(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    LONG adopt_status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt)
{
    AK_MESSAGE_BUFFER buffer;
    PYUMEDISK_ADOPT_STAGING_ACK payload;
    AK_STATUS status;

    if (disk_handle == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolMessageAllocate(
        YumeDiskCommandAdoptStagingAck,
        (ULONG)sizeof(YUMEDISK_ADOPT_STAGING_ACK),
        (ULONG)sizeof(YUMEDISK_ADOPT_STAGING_ACK),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandAdoptStagingAck,
        (ULONG)sizeof(YUMEDISK_ADOPT_STAGING_ACK),
        session_id,
        0ull,
        disk_handle,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    payload = (PYUMEDISK_ADOPT_STAGING_ACK)buffer.Message->Payload;
    payload->Status = adopt_status;
    payload->AdoptedCount = adopted_count;
    payload->RemainingCount = remaining_count;
    payload->Reserved = attempt;

    status = AkProtocolSendShortCommand(file, &buffer);
    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolCancelSlot(
    HANDLE file,
    UINT64 session_id,
    UINT32 disk_handle,
    UINT32 slot_type,
    UINT64 slot_id)
{
    AK_MESSAGE_BUFFER buffer;
    YUMEDISK_CANCEL_SLOT* payload;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandCancelSlot,
        (ULONG)sizeof(YUMEDISK_CANCEL_SLOT),
        (ULONG)sizeof(YUMEDISK_CANCEL_SLOT),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandCancelSlot,
        (ULONG)sizeof(YUMEDISK_CANCEL_SLOT),
        session_id,
        0ull,
        disk_handle,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    payload = (PYUMEDISK_CANCEL_SLOT)buffer.Message->Payload;
    payload->SlotId = slot_id;
    payload->SlotType = slot_type;
    payload->DiskHandle = disk_handle;

    status = AkProtocolSendShortCommand(file, &buffer);
    if (status == AK_STATUS_NOT_FOUND) {
        status = AK_STATUS_SUCCESS;
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}
