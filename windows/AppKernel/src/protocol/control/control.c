#include "protocol/control/control.h"

#include "protocol/message/message.h"

#include <setupapi.h>
#include <string.h>

static AK_STATUS AkProtocolValidateKmdfInfoResponse(
    const AK_PROTOCOL_MESSAGE_BUFFER* buffer,
    YUMEDISK_KMDF_INFO* out_info,
    UINT64* out_session_id)
{
    if ((buffer == NULL) || (buffer->Message == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (buffer->Message->Header.Status != AK_STATUS_SUCCESS) {
        return buffer->Message->Header.Status;
    }

    if (buffer->Message->Header.PayloadLength < sizeof(YUMEDISK_KMDF_INFO)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    if (out_session_id != NULL) {
        if (buffer->Message->Header.SessionId == 0ull) {
            return AK_STATUS_DEVICE_NOT_READY;
        }

        *out_session_id = buffer->Message->Header.SessionId;
    }

    if (out_info != NULL) {
        *out_info = *(const YUMEDISK_KMDF_INFO*)buffer->Message->Payload;
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkProtocolValidateScsiInfoResponse(
    const AK_PROTOCOL_MESSAGE_BUFFER* buffer,
    YUMEDISK_SCSI_INFO* out_info)
{
    if ((buffer == NULL) || (buffer->Message == NULL) || (out_info == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (buffer->Message->Header.Status != AK_STATUS_SUCCESS) {
        return buffer->Message->Header.Status;
    }

    if (buffer->Message->Header.PayloadLength < sizeof(YUMEDISK_SCSI_INFO)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    *out_info = *(const YUMEDISK_SCSI_INFO*)buffer->Message->Payload;

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkProtocolOpenInterfacePath(
    PCWSTR device_path,
    HANDLE* out_file,
    DWORD* out_error)
{
    HANDLE file;

    file = CreateFileW(
        device_path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD error;

        error = GetLastError();
        if (out_error != NULL) {
            *out_error = error;
        }

        return AkFromWin32Error(error);
    }

    if (out_error != NULL) {
        *out_error = ERROR_SUCCESS;
    }

    *out_file = file;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkProtocolOpenControlDevice(
    HANDLE* out_file)
{
    const ULONGLONG timeout_ms = 2000ull;
    const DWORD retry_delay_ms = 100u;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    DWORD last_error;
    AK_STATUS last_status;

    if (out_file == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_file = INVALID_HANDLE_VALUE;
    last_error = ERROR_NOT_FOUND;
    last_status = AK_STATUS_NOT_FOUND;

    for (;;) {
        HDEVINFO info_set;
        DWORD index;

        info_set = SetupDiGetClassDevsW(
            &GUID_YUMEDISK_CONTROL,
            NULL,
            NULL,
            DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
        if (info_set == INVALID_HANDLE_VALUE) {
            last_error = GetLastError();
            last_status = AkFromWin32Error(last_error);
        } else {
            index = 0u;
            for (;;) {
                SP_DEVICE_INTERFACE_DATA interface_data;
                DWORD required_size;
                PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail_data;
                DWORD open_error;
                AK_STATUS status;

                ZeroMemory(&interface_data, sizeof(interface_data));
                interface_data.cbSize = sizeof(interface_data);

                if (!SetupDiEnumDeviceInterfaces(
                        info_set,
                        NULL,
                        &GUID_YUMEDISK_CONTROL,
                        index,
                        &interface_data)) {
                    DWORD enum_error;

                    enum_error = GetLastError();
                    /* 枚举到底不是失败：接口打开过但失败时，保留那次 CreateFile 的
                       错误码与状态，别让 ERROR_NO_MORE_ITEMS 把它盖掉。 */
                    if (enum_error == ERROR_NO_MORE_ITEMS) {
                        if (last_status == AK_STATUS_NOT_FOUND) {
                            last_error = enum_error;
                        }
                    } else {
                        last_error = enum_error;
                        last_status = AkFromWin32Error(enum_error);
                    }
                    break;
                }

                required_size = 0u;
                if (!SetupDiGetDeviceInterfaceDetailW(
                        info_set,
                        &interface_data,
                        NULL,
                        0u,
                        &required_size,
                        NULL)) {
                    last_error = GetLastError();
                    if (last_error != ERROR_INSUFFICIENT_BUFFER) {
                        last_status = AkFromWin32Error(last_error);
                        break;
                    }
                }

                detail_data = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)AkAllocZero(required_size);
                if (detail_data == NULL) {
                    last_status = AK_STATUS_INSUFFICIENT_RESOURCES;
                    last_error = ERROR_OUTOFMEMORY;
                    break;
                }

                detail_data->cbSize = sizeof(*detail_data);
                if (!SetupDiGetDeviceInterfaceDetailW(
                        info_set,
                        &interface_data,
                        detail_data,
                        required_size,
                        NULL,
                        NULL)) {
                    last_error = GetLastError();
                    last_status = AkFromWin32Error(last_error);
                    AkFree(detail_data);
                    break;
                }

                open_error = ERROR_SUCCESS;
                status = AkProtocolOpenInterfacePath(detail_data->DevicePath, out_file, &open_error);
                AkFree(detail_data);

                if (status == AK_STATUS_SUCCESS) {
                    last_status = status;
                    last_error = ERROR_SUCCESS;
                    break;
                }

                last_status = status;
                last_error = open_error;
                ++index;
            }

            SetupDiDestroyDeviceInfoList(info_set);
        }

        if (*out_file != INVALID_HANDLE_VALUE) {
            return AK_STATUS_SUCCESS;
        }

        if ((last_status != AK_STATUS_NOT_FOUND) ||
            (GetTickCount64() >= deadline)) {
            break;
        }

        Sleep(retry_delay_ms);
    }

    SetLastError(last_error);
    return last_status;
}

AK_STATUS AkProtocolQueryKmdfInfo(
    HANDLE file,
    YUMEDISK_KMDF_INFO* out_info,
    UINT64* out_session_id)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandQueryKmdfInfo,
        0u,
        (ULONG)sizeof(YUMEDISK_KMDF_INFO),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolSendMessage(file, &buffer);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolValidateKmdfInfoResponse(&buffer, out_info, out_session_id);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolQueryScsiInfo(
    HANDLE file,
    YUMEDISK_SCSI_INFO* out_info)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    if (out_info == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolMessageAllocate(
        YumeDiskCommandQueryScsiInfo,
        0u,
        (ULONG)sizeof(YUMEDISK_SCSI_INFO),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolSendMessage(file, &buffer);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolValidateScsiInfoResponse(&buffer, out_info);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolQuerySessionId(
    HANDLE file,
    UINT64* out_session_id)
{
    return AkProtocolQueryKmdfInfo(file, NULL, out_session_id);
}

AK_STATUS AkProtocolSendHeartbeat(
    HANDLE file,
    UINT64 session_id)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandHeartbeat,
        0u,
        0u,
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandHeartbeat,
        0u,
        session_id,
        0ull,
        0u,
        0u);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    status = AkProtocolSendShortCommand(file, &buffer);

    AkProtocolMessageRelease(&buffer);
    return status;
}

AK_STATUS AkProtocolRemoveAllDisks(
    HANDLE file,
    UINT64 session_id,
    ULONG flags)
{
    AK_PROTOCOL_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandRemoveAllDisks,
        0u,
        0u,
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolMessageReset(
        &buffer,
        YumeDiskCommandRemoveAllDisks,
        0u,
        session_id,
        0ull,
        0u,
        flags);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&buffer);
        return status;
    }

    status = AkProtocolSendShortCommand(file, &buffer);

    AkProtocolMessageRelease(&buffer);
    return status;
}

