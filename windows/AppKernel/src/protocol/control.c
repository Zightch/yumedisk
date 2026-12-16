#include "protocol/protocol.h"

#include <setupapi.h>

/* Resolve the published control interface once. Discovery, installation
   and recovery policy belong to the host. Never replace the first error. */
AK_STATUS AkProtocolOpenControlDevice(HANDLE* out_file)
{
    SP_DEVICE_INTERFACE_DATA item = {0};
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = NULL;
    HDEVINFO devices;
    DWORD size = 0;
    DWORD error;

    if (out_file == NULL) return AK_STATUS_INVALID_PARAMETER;
    *out_file = INVALID_HANDLE_VALUE;
    devices = SetupDiGetClassDevsW(&GUID_YUMEDISK_CONTROL, NULL, NULL,
                                   DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return AkStatusFromWin32(GetLastError());

    item.cbSize = sizeof(item);
    if (!SetupDiEnumDeviceInterfaces(devices, NULL, &GUID_YUMEDISK_CONTROL, 0, &item)) {
        error = GetLastError();
        goto done;
    }
    if (SetupDiGetDeviceInterfaceDetailW(devices, &item, NULL, 0, &size, NULL)) {
        error = ERROR_INVALID_DATA;
        goto done;
    }
    error = GetLastError();
    if (error != ERROR_INSUFFICIENT_BUFFER) goto done;
    detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)AkAllocZero(size);
    if (detail == NULL) {
        error = ERROR_OUTOFMEMORY;
        goto done;
    }
    detail->cbSize = sizeof(*detail);
    if (!SetupDiGetDeviceInterfaceDetailW(devices, &item, detail, size, NULL, NULL)) {
        error = GetLastError();
        goto done;
    }
    *out_file = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, NULL);
    error = *out_file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
done:
    AkFree(detail);
    (void)SetupDiDestroyDeviceInfoList(devices);
    if (error == ERROR_SUCCESS) return AK_STATUS_SUCCESS;
    SetLastError(error);
    return error == ERROR_NO_MORE_ITEMS ? AK_STATUS_NOT_FOUND : AkStatusFromWin32(error);
}

AK_STATUS AkProtocolQueryKmdfInfo(
    HANDLE file,
    YUMEDISK_KMDF_INFO* out_info,
    UINT64* out_session_id)
{
    AK_SHORT_COMMAND query = {0};
    AK_STATUS status;

    query.Header.Command = YumeDiskCommandQueryKmdfInfo;
    status = AkProtocolSendShortCommand(file, &query);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    if (query.Header.PayloadLength < sizeof(query.Payload.Info)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    if (out_session_id != NULL) {
        if (query.Header.SessionId == 0ull) {
            return AK_STATUS_DEVICE_NOT_READY;
        }
        *out_session_id = query.Header.SessionId;
    }
    if (out_info != NULL) {
        *out_info = query.Payload.Info;
    }
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolSendHeartbeat(HANDLE file, UINT64 session_id)
{
    AK_SHORT_COMMAND heartbeat = {0};
    heartbeat.Header.Command = YumeDiskCommandHeartbeat;
    heartbeat.Header.SessionId = session_id;
    return AkProtocolSendShortCommand(file, &heartbeat);
}

AK_STATUS AkProtocolRemoveAllDisks(HANDLE file, UINT64 session_id, ULONG flags)
{
    AK_SHORT_COMMAND remove = {0};
    remove.Header.Command = YumeDiskCommandRemoveAllDisks;
    remove.Header.SessionId = session_id;
    remove.Header.Flags = flags;
    return AkProtocolSendShortCommand(file, &remove);
}
