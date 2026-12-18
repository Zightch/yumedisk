#include "driver_version.h"

#include <Windows.h>
#include <setupapi.h>
#include <winioctl.h>

#include <string>
#include <vector>

#include "yumedisk_proto.h"

namespace setup_helper {

namespace {

struct QueryResult {
    enum class Kind {
        Unknown,
        Version
    };

    Kind kind;
    std::wstring version;
};

QueryResult QueryVersionFromDevice(HANDLE file) {
    BYTE input[YUMEDISK_MESSAGE_BASE_SIZE] = {};
    BYTE output[YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO)] = {};

    auto* request = reinterpret_cast<PYUMEDISK_MESSAGE>(input);
    request->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE;
    request->Header.Command = YumeDiskCommandQueryKmdfInfo;

    DWORD returned = 0;
    if (!DeviceIoControl(
            file,
            IOCTL_YUMEDISK_APP_COMMAND,
            input,
            sizeof(input),
            output,
            sizeof(output),
            &returned,
            nullptr)) {
        return {QueryResult::Kind::Unknown, {}};
    }

    if (returned < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO)) {
        return {QueryResult::Kind::Unknown, {}};
    }

    const auto* response = reinterpret_cast<const YUMEDISK_MESSAGE*>(output);
    if (response->Header.Status != 0 ||
        response->Header.PayloadLength < sizeof(YUMEDISK_KMDF_INFO)) {
        return {QueryResult::Kind::Unknown, {}};
    }

    const ULONG version = *reinterpret_cast<const ULONG*>(response->Payload);
    const std::wstring text =
        std::to_wstring(YUMEDISK_VERSION_MAJOR(version)) + L"." +
        std::to_wstring(YUMEDISK_VERSION_MINOR(version)) + L"." +
        std::to_wstring(YUMEDISK_VERSION_PATCH(version)) + L"." +
        std::to_wstring(YUMEDISK_VERSION_BUILD(version));
    return {QueryResult::Kind::Version, text};
}

}  // namespace

std::wstring QueryInstalledDriverVersion() {
    HDEVINFO infoSet = SetupDiGetClassDevsW(
        &GUID_YUMEDISK_CONTROL,
        nullptr,
        nullptr,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (infoSet == INVALID_HANDLE_VALUE) {
        return L"unknown";
    }

    bool interfaceFound = false;
    bool sharingViolation = false;
    std::wstring version;

    for (DWORD index = 0;; ++index) {
        SP_DEVICE_INTERFACE_DATA interfaceData = {};
        interfaceData.cbSize = sizeof(interfaceData);
        if (!SetupDiEnumDeviceInterfaces(
                infoSet,
                nullptr,
                &GUID_YUMEDISK_CONTROL,
                index,
                &interfaceData)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                interfaceFound = true;
            }
            break;
        }
        interfaceFound = true;

        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(
            infoSet,
            &interfaceData,
            nullptr,
            0,
            &requiredSize,
            nullptr);
        if (requiredSize < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            continue;
        }

        std::vector<BYTE> detailBuffer(requiredSize);
        auto* detail =
            reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detailBuffer.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(
                infoSet,
                &interfaceData,
                detail,
                requiredSize,
                nullptr,
                nullptr)) {
            continue;
        }

        HANDLE file = CreateFileW(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (error == ERROR_SHARING_VIOLATION || error == ERROR_BUSY) {
                sharingViolation = true;
            }
            continue;
        }

        const QueryResult result = QueryVersionFromDevice(file);
        CloseHandle(file);
        if (result.kind == QueryResult::Kind::Version) {
            version = result.version;
            break;
        }
    }

    SetupDiDestroyDeviceInfoList(infoSet);

    if (!interfaceFound) {
        return L"none";
    }
    if (sharingViolation) {
        return L"busy";
    }
    if (version.empty()) {
        return L"unknown";
    }
    return version;
}

}  // namespace setup_helper
