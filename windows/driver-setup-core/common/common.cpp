#include "common/common.h"

#include <devguid.h>

#include <climits>
#include <cwctype>
#include <iostream>

namespace devtidy {

const DeviceSpec kKmdfDevice = {
    L"YumeDiskKMDF",
    L"Root\\YumeDiskKMDF",
    L"System",
    &GUID_DEVCLASS_SYSTEM
};

// 总线退出后清除断开的子节点，以及早期版本创建的根适配器。
const std::array<DeviceSpec, 4> kCleanupDevices = {{
    {L"YumeDiskDisk", L"SCSI\\DiskZightch_YumeDisk________", L"DiskDrive", &GUID_DEVCLASS_DISKDRIVE, true},
    {L"YumeDiskDisk-legacy", L"SCSI\\Disk_ZightchYumeDisk________", L"DiskDrive", &GUID_DEVCLASS_DISKDRIVE, true},
    {L"YumeDiskSCSI", L"YumeDisk\\SCSIAdapter", L"SCSIAdapter", &GUID_DEVCLASS_SCSIADAPTER, true},
    {L"YumeDiskSCSI-legacy", L"Root\\YumeDiskSCSI", L"SCSIAdapter", &GUID_DEVCLASS_SCSIADAPTER}
}};

const std::array<DriverPackageSpec, 3> kDriverPackages = {{
    {L"YumeDiskSCSI", L"YumeDiskSCSI.inf", L"YumeDiskSCSI.cat", nullptr, false},
    {L"YumeDiskKMDF", L"YumeDiskKMDF.inf", L"YumeDiskKMDF.cat", &kKmdfDevice, false},
    {L"YumeDiskDisk", L"YumeDiskDisk.inf", L"YumeDiskDisk.cat", nullptr, true}
}};

std::vector<fs::path> DriverPackageSpec::files() const {
    std::vector<fs::path> result{infFileName, catalogFileName};
    if (!optional) {
        result.emplace_back(std::wstring(name) + L".sys");
    }
    return result;
}

namespace {

fs::path GetExecutablePath() {
    std::wstring buffer(MAX_PATH, L'\0');

    for (;;) {
        const DWORD length = GetModuleFileNameW(
            nullptr,
            buffer.data(),
            static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return {};
        }
        if (length < buffer.size() - 1) {
            buffer.resize(length);
            return fs::path(buffer);
        }

        buffer.resize(buffer.size() * 2);
    }
}

void WriteLogLine(std::ostream& stream, const std::string& prefix, const std::wstring& message) {
    stream << prefix << WideToUtf8(message) << std::endl;
}

}  // namespace

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }

    const int size = WideCharToMultiByte(
        CP_UTF8,
        0,
        value.data(),
        static_cast<int>(value.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (size <= 0) {
        return {};
    }

    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8,
        0,
        value.data(),
        static_cast<int>(value.size()),
        result.data(),
        size,
        nullptr,
        nullptr);
    return result;
}

std::string WideToUtf8(const wchar_t* value) {
    if (value == nullptr) {
        return {};
    }

    return WideToUtf8(std::wstring(value));
}

std::wstring AnsiToWide(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    if (value.size() > static_cast<size_t>(INT_MAX)) {
        return {};
    }

    const int length = static_cast<int>(value.size());
    const int size = MultiByteToWideChar(
        CP_ACP,
        0,
        value.data(),
        length,
        nullptr,
        0);
    if (size <= 0) {
        return {};
    }

    std::wstring result(static_cast<size_t>(size), L'\0');
    if (MultiByteToWideChar(
            CP_ACP,
            0,
            value.data(),
            length,
            result.data(),
            size) != size) {
        return {};
    }
    return result;
}

void LogInfo(const std::wstring& message) {
    WriteLogLine(std::cout, "[信息] ", message);
}

void LogError(const std::wstring& message) {
    WriteLogLine(std::cerr, "[错误] ", message);
}

void LogInfoDevice(const wchar_t* device, const std::wstring& message) {
    const std::string prefix =
        std::string("[信息][") + WideToUtf8(device) + "] ";
    WriteLogLine(std::cout, prefix, message);
}

void LogErrorDevice(const wchar_t* device, const std::wstring& message) {
    const std::string prefix =
        std::string("[错误][") + WideToUtf8(device) + "] ";
    WriteLogLine(std::cerr, prefix, message);
}

std::wstring GetLastErrorMessage(DWORD error) {
    auto trimMessage = [](std::wstring message) {
        while (!message.empty() &&
               (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
            message.pop_back();
        }
        return message;
    };

    auto formatFromModule = [&](HMODULE module) -> std::wstring {
        wchar_t* buffer = nullptr;
        DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
            FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS;
        if (module != nullptr) {
            flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                FORMAT_MESSAGE_FROM_HMODULE |
                FORMAT_MESSAGE_IGNORE_INSERTS;
        }

        const DWORD length = FormatMessageW(
            flags,
            module,
            error,
            0,
            reinterpret_cast<LPWSTR>(&buffer),
            0,
            nullptr);
        std::wstring message;
        if (length != 0 && buffer != nullptr) {
            message = trimMessage(std::wstring(buffer, length));
        }
        if (buffer != nullptr) {
            LocalFree(buffer);
        }
        return message;
    };

    std::wstring message = formatFromModule(nullptr);
    if (message.empty()) {
        HMODULE setupApi = LoadLibraryW(L"setupapi.dll");
        if (setupApi != nullptr) {
            message = formatFromModule(setupApi);
            FreeLibrary(setupApi);
        }
    }

    wchar_t codeBuffer[48] = {};
    swprintf_s(
        codeBuffer,
        L"0x%08X (%lu)",
        error,
        static_cast<unsigned long>(error));

    // SetupAPI / driver-store failures often have no system text; always surface the raw code.
    if (message.empty()) {
        return std::wstring(L"错误码 ") + codeBuffer;
    }
    return message + L" [错误码 " + codeBuffer + L"]";
}

fs::path GetPackageRootFromExecutable() {
    const fs::path exePath = GetExecutablePath();
    if (exePath.empty()) {
        return {};
    }

    return exePath.parent_path();
}

bool EqualInsensitive(const std::wstring& left, const std::wstring& right) {
    if (left.size() != right.size()) {
        return false;
    }

    for (size_t index = 0; index < left.size(); ++index) {
        if (towlower(left[index]) != towlower(right[index])) {
            return false;
        }
    }

    return true;
}

bool MultiSzContains(const std::vector<wchar_t>& buffer, const std::wstring& value) {
    size_t offset = 0;
    while (offset < buffer.size() && buffer[offset] != L'\0') {
        const std::wstring item(&buffer[offset]);
        if (EqualInsensitive(item, value)) {
            return true;
        }

        offset += item.size() + 1;
    }

    return false;
}

}  // namespace devtidy
