#include "protocol/protocol.h"

#include <string.h>

AK_STATUS AkProtocolCreateDisk(
    HANDLE file,
    UINT64 session_id,
    const AK_DISK_PARAMS* params,
    UINT32 disk_handle)
{
    AK_SHORT_COMMAND command = {0};
    YUMEDISK_CREATE_DISK* payload = &command.Payload.Create;

    if (params == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((params->SectorSize == 0u) || (params->DiskSizeBytes == 0ull)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    command.Header.Command = YumeDiskCommandCreateDisk;
    command.Header.SessionId = session_id;
    command.Header.DiskHandle = disk_handle;
    command.Header.PayloadLength = sizeof(*payload);
    payload->SectorSize = params->SectorSize;
    payload->WriteSlotBytes = params->PageDelivery ? 0u : params->WriteSlotBytes;
    payload->ReadOnly = (params->ReadOnly != 0u) ? 1u : 0u;
    payload->Flags = (params->PageDelivery != 0u)
                         ? YUMEDISK_CREATE_DISK_FLAG_PAGE
                         : 0u;
    payload->SectorCount = params->DiskSizeBytes / params->SectorSize;
    payload->DiskSizeBytes = params->DiskSizeBytes;
    payload->MediaSection = (params->PageDelivery != 0u) ? params->MediaSection : 0ull;
    (void)memcpy(
        payload->FriendlyName,
        params->FriendlyName,
        sizeof(payload->FriendlyName));
    payload->FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1u] = L'\0';

    return AkProtocolSendShortCommand(file, &command);
}

AK_STATUS AkProtocolRemoveDisk(
    HANDLE file, UINT64 session_id, UINT32 disk_handle, ULONG flags)
{
    AK_SHORT_COMMAND command = {0};
    command.Header.Command = YumeDiskCommandRemoveDisk;
    command.Header.SessionId = session_id;
    command.Header.DiskHandle = disk_handle;
    command.Header.PayloadLength = sizeof(command.Payload.Remove);
    command.Payload.Remove.DiskHandle = disk_handle;
    command.Payload.Remove.Flags = flags;
    return AkProtocolSendShortCommand(file, &command);
}

AK_STATUS AkProtocolNotifyDataChanged(HANDLE file, UINT64 session_id, UINT32 disk_handle)
{
    AK_SHORT_COMMAND command = {0};
    if (disk_handle == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    command.Header.Command = YumeDiskCommandNotifyDataChanged;
    command.Header.SessionId = session_id;
    command.Header.DiskHandle = disk_handle;
    return AkProtocolSendShortCommand(file, &command);
}

AK_STATUS AkProtocolStopResponse(
    HANDLE file, UINT64 session_id, UINT32 disk_handle, LONG status_value, UINT32 attempt)
{
    AK_SHORT_COMMAND command = {0};
    if (disk_handle == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    command.Header.Command = YumeDiskCommandStopResponse;
    command.Header.SessionId = session_id;
    command.Header.DiskHandle = disk_handle;
    command.Header.PayloadLength = sizeof(command.Payload.Stop);
    command.Payload.Stop.Status = status_value;
    command.Payload.Stop.Attempt = attempt;
    return AkProtocolSendShortCommand(file, &command);
}

void AkProtocolCancelBatch(
    HANDLE file,
    AK_ASYNC_IO* async_io,
    const AK_MESSAGE_BUFFER* request)
{
    AK_SHORT_COMMAND cancel = {0};
    const YUMEDISK_HEADER* posted;

    if (!async_io->Active) {
        return;
    }
    AkProtocolAsyncIoCancel(file, async_io);
    /* Older drivers may require an explicit CancelSlot. A completed batch
       needs only Finish, even if cancellation raced its normal completion. */
    if (WaitForSingleObject(async_io->Overlapped.hEvent, 0u) == WAIT_OBJECT_0) {
        return;
    }
    posted = &request->Message->Header;
    if ((posted->TxId == 0ull) ||
        ((posted->Command != YumeDiskCommandReadBatch) &&
         (posted->Command != YumeDiskCommandWriteBatch))) {
        return;
    }
    cancel.Header.Command = YumeDiskCommandCancelSlot;
    cancel.Header.PayloadLength = sizeof(cancel.Payload.Cancel);
    cancel.Header.SessionId = posted->SessionId;
    cancel.Header.DiskHandle = posted->DiskHandle;
    cancel.Payload.Cancel.SlotId = posted->TxId;
    cancel.Payload.Cancel.SlotType = (posted->Command == YumeDiskCommandReadBatch)
        ? YumeDiskSlotTypeRead : YumeDiskSlotTypeWrite;
    cancel.Payload.Cancel.DiskHandle = posted->DiskHandle;
    (void)AkProtocolSendShortCommand(file, &cancel);
}
