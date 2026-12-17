#include "probe.h"
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

HANDLE OpenControlDevice()
{
    HDEVINFO infoSet = SetupDiGetClassDevsW(
        &GUID_YUMEDISK_CONTROL,
        nullptr,
        nullptr,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (infoSet == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE control = INVALID_HANDLE_VALUE;
    DWORD lastError = ERROR_NOT_FOUND;
    for (DWORD index = 0;; ++index) {
        SP_DEVICE_INTERFACE_DATA interfaceData{};
        interfaceData.cbSize = sizeof(interfaceData);
        if (!SetupDiEnumDeviceInterfaces(
                infoSet,
                nullptr,
                &GUID_YUMEDISK_CONTROL,
                index,
                &interfaceData)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                lastError = GetLastError();
            }
            break;
        }

        DWORD required = 0;
        SetupDiGetDeviceInterfaceDetailW(
            infoSet,
            &interfaceData,
            nullptr,
            0,
            &required,
            nullptr);
        if (required == 0) {
            lastError = GetLastError();
            continue;
        }

        std::vector<unsigned char> detailBuffer(required);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detailBuffer.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(
                infoSet,
                &interfaceData,
                detail,
                required,
                nullptr,
                nullptr)) {
            lastError = GetLastError();
            continue;
        }

        control = CreateFileW(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (control != INVALID_HANDLE_VALUE) {
            break;
        }

        lastError = GetLastError();
    }

    SetupDiDestroyDeviceInfoList(infoSet);
    if (control == INVALID_HANDLE_VALUE) {
        SetLastError(lastError);
    }
    return control;
}

// The low event-handle bit keeps a synchronous management command out of the
// completion port that carries the batch and event completions.
bool SendManagementCommand(
    HANDLE control,
    std::vector<unsigned char>& message,
    void* outputBuffer,
    DWORD outputLength,
    DWORD* transferredOut)
{
    HANDLE eventHandle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (eventHandle == nullptr) {
        return false;
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = reinterpret_cast<HANDLE>(
        reinterpret_cast<ULONG_PTR>(eventHandle) | static_cast<ULONG_PTR>(1));
    DWORD transferred = 0;
    if (outputBuffer == nullptr) {
        outputBuffer = message.data();
        outputLength = static_cast<DWORD>(message.size());
    }

    BOOL ok = DeviceIoControl(
        control,
        IOCTL_YUMEDISK_APP_COMMAND,
        message.data(),
        static_cast<DWORD>(message.size()),
        outputBuffer,
        outputLength,
        &transferred,
        &overlapped);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        ok = GetOverlappedResult(control, &overlapped, &transferred, TRUE);
    }

    if (transferredOut != nullptr) {
        *transferredOut = transferred;
    }
    CloseHandle(eventHandle);
    return ok != FALSE;
}

bool QuerySession(HANDLE control, UINT64* sessionId)
{
    /* QueryKmdfInfo takes no request payload and writes YUMEDISK_KMDF_INFO
       back through a separate output buffer: the request header Size must
       equal the input length, so the response capacity cannot be folded into
       the request vector. */
    const size_t responseSize = YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO);
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandQueryKmdfInfo,
        0,
        0,
        0,
        0);
    std::vector<unsigned char> output(responseSize, 0);
    DWORD transferred = 0;
    if (!SendManagementCommand(
            control,
            message,
            output.data(),
            static_cast<DWORD>(output.size()),
            &transferred) ||
        transferred < responseSize) {
        return false;
    }

    auto* response = reinterpret_cast<PYUMEDISK_MESSAGE>(output.data());
    if (response->Header.Status < 0 || response->Header.SessionId == 0) {
        SetLastError(ERROR_BAD_COMMAND);
        return false;
    }

    *sessionId = response->Header.SessionId;
    return true;
}

bool SendHeartbeat(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(message, YumeDiskCommandHeartbeat, runtime->SessionId, 0, 0);
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

bool CreateDisk(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandCreateDisk,
        runtime->SessionId,
        0,
        kDiskHandle,
        sizeof(YUMEDISK_CREATE_DISK));
    auto* request = reinterpret_cast<PYUMEDISK_CREATE_DISK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    request->SectorSize = kSectorSize;
    request->ReadOnly = 0;
    request->Flags =
        runtime->Path == ProbePath::Page ? YUMEDISK_CREATE_DISK_FLAG_PAGE : 0;
    request->WriteSlotBytes = kMaximumTransfer;
    request->SectorCount = kBackingSize / kSectorSize;
    request->DiskSizeBytes = kBackingSize;
    request->MediaSection = runtime->Path == ProbePath::Page
        ? static_cast<ULONGLONG>(reinterpret_cast<ULONG_PTR>(runtime->MediaSection))
        : 0;
    wcscpy_s(
        request->FriendlyName,
        runtime->Path == ProbePath::Page
            ? L"Layer2 PageProbe"
            : L"Layer2 SlotProbe");
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    const LONG status =
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status;
    if (status < 0) {
        fwprintf(
            stderr,
            L"create disk status=0x%08lX\n",
            static_cast<unsigned long>(status));
    }
    return status >= 0;
}

bool RemoveDisk(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandRemoveDisk,
        runtime->SessionId,
        0,
        kDiskHandle,
        sizeof(YUMEDISK_REMOVE_DISK));
    auto* request = reinterpret_cast<PYUMEDISK_REMOVE_DISK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    request->DiskHandle = kDiskHandle;
    request->Flags = 0;
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

bool SendStopResponse(Runtime* runtime, UINT32 attempt, LONG* outStatus)
{
    if (outStatus != nullptr) {
        *outStatus = kStatusInvalidParameter;
    }
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandStopResponse,
        runtime->SessionId,
        0,
        kDiskHandle,
        sizeof(YUMEDISK_STOP_RESPONSE));
    auto* response = reinterpret_cast<PYUMEDISK_STOP_RESPONSE>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    response->Status = 0;
    /* 回显 StopRequest 的 attempt：驱动只接受当前等待编号的应答。同意时
       KMDF 保持这次 IOCTL 挂起，直到 SCSI 提交移除或拒绝裁决才完成。 */
    response->Attempt = attempt;
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    const LONG status =
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status;
    if (outStatus != nullptr) {
        *outStatus = status;
    }
    return status >= 0;
}
