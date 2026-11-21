#include "device_ops/device_ops.h"

#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <vector>

#ifndef SUOI_FORCEDELETE
#define SUOI_FORCEDELETE 0x0001
#endif

namespace devtidy {

namespace {

using DiUninstallDeviceFn = BOOL(WINAPI*)(HWND, HDEVINFO, PSP_DEVINFO_DATA, DWORD, PBOOL);
using DiUninstallDriverWFn = BOOL(WINAPI*)(HWND, LPCWSTR, DWORD, PBOOL);

std::wstring ToLowerCopy(std::wstring value) {
    for (wchar_t& ch : value) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return value;
}

bool BytesContainAsciiTokenInsensitive(const std::vector<char>& bytes, const std::string& tokenAscii) {
    if (tokenAscii.empty() || bytes.size() < tokenAscii.size()) {
        return false;
    }

    auto lower = [](char ch) -> char {
        if (ch >= 'A' && ch <= 'Z') {
            return static_cast<char>(ch - 'A' + 'a');
        }
        return ch;
    };

    for (size_t index = 0; index + tokenAscii.size() <= bytes.size(); ++index) {
        bool matched = true;
        for (size_t offset = 0; offset < tokenAscii.size(); ++offset) {
            if (lower(bytes[index + offset]) != lower(tokenAscii[offset])) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

bool BytesContainUtf16TokenInsensitive(const std::vector<char>& bytes, const std::wstring& token) {
    if (token.empty() || bytes.size() < token.size() * sizeof(wchar_t)) {
        return false;
    }

    const size_t wcharCount = bytes.size() / sizeof(wchar_t);
    const auto* wide = reinterpret_cast<const wchar_t*>(bytes.data());
    const std::wstring needle = ToLowerCopy(token);

    for (size_t index = 0; index + needle.size() <= wcharCount; ++index) {
        bool matched = true;
        for (size_t offset = 0; offset < needle.size(); ++offset) {
            if (towlower(wide[index + offset]) != needle[offset]) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

bool ReadFileBytes(const fs::path& path, std::vector<char>* bytes) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return false;
    }
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size <= 0) {
        return false;
    }
    input.seekg(0, std::ios::beg);
    bytes->resize(static_cast<size_t>(size));
    input.read(bytes->data(), static_cast<std::streamsize>(size));
    return static_cast<bool>(input);
}

std::wstring TryReadCatalogFileName(const fs::path& sourceInfPath) {
    std::vector<char> bytes;
    if (!ReadFileBytes(sourceInfPath, &bytes)) {
        return {};
    }

    // INF CatalogFile values are ASCII in our packages, e.g. CatalogFile = YumeDiskSCSI.cat
    const std::string content(bytes.begin(), bytes.end());
    const std::string lower = [&content]() {
        std::string value = content;
        for (char& ch : value) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        return value;
    }();

    const std::string key = "catalogfile";
    size_t pos = lower.find(key);
    if (pos == std::string::npos) {
        return {};
    }
    pos = lower.find('=', pos);
    if (pos == std::string::npos) {
        return {};
    }
    ++pos;
    while (pos < content.size() && (content[pos] == ' ' || content[pos] == '\t')) {
        ++pos;
    }
    size_t end = pos;
    while (end < content.size() &&
           content[end] != '\r' &&
           content[end] != '\n' &&
           content[end] != ';' &&
           content[end] != ' ' &&
           content[end] != '\t') {
        ++end;
    }
    if (end <= pos) {
        return {};
    }
    return std::wstring(content.begin() + static_cast<std::ptrdiff_t>(pos),
                        content.begin() + static_cast<std::ptrdiff_t>(end));
}

bool OemInfMatchesDriverPackage(
    const fs::path& oemInfPath,
    const DeviceSpec& spec,
    const std::wstring& catalogFileName
) {
    std::vector<char> bytes;
    if (!ReadFileBytes(oemInfPath, &bytes)) {
        return false;
    }

    const std::string hardwareIdUtf8 = WideToUtf8(spec.hardwareId);
    if (BytesContainAsciiTokenInsensitive(bytes, hardwareIdUtf8) ||
        BytesContainUtf16TokenInsensitive(bytes, spec.hardwareId)) {
        return true;
    }

    if (!catalogFileName.empty()) {
        const std::string catalogUtf8 = WideToUtf8(catalogFileName);
        if (BytesContainAsciiTokenInsensitive(bytes, catalogUtf8) ||
            BytesContainUtf16TokenInsensitive(bytes, catalogFileName)) {
            return true;
        }
    }

    // Fallback: package leaf name, e.g. YumeDiskSCSI
    const std::string packageNameUtf8 = WideToUtf8(spec.packageDirName);
    return BytesContainAsciiTokenInsensitive(bytes, packageNameUtf8) ||
        BytesContainUtf16TokenInsensitive(bytes, spec.packageDirName);
}

std::vector<std::wstring> FindPublishedOemInfFileNames(
    const DeviceSpec& spec,
    const fs::path& sourceInfPath
) {
    std::vector<std::wstring> matches;

    wchar_t windowsDirectory[MAX_PATH] = {};
    const UINT length = GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return matches;
    }

    const fs::path infDirectory = fs::path(windowsDirectory) / L"INF";
    std::error_code ec;
    if (!fs::exists(infDirectory, ec) || !fs::is_directory(infDirectory, ec)) {
        return matches;
    }

    std::wstring catalogFileName;
    if (!sourceInfPath.empty()) {
        catalogFileName = TryReadCatalogFileName(sourceInfPath);
    }

    for (const fs::directory_entry& entry : fs::directory_iterator(infDirectory, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec) || ec) {
            continue;
        }

        const std::wstring fileName = entry.path().filename().native();
        const std::wstring lowerName = ToLowerCopy(fileName);
        if (lowerName.rfind(L"oem", 0) != 0 ||
            lowerName.size() < 5 ||
            lowerName.substr(lowerName.size() - 4) != L".inf") {
            continue;
        }

        if (OemInfMatchesDriverPackage(entry.path(), spec, catalogFileName)) {
            matches.push_back(fileName);
        }
    }

    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

std::vector<DeviceInstance> EnumerateDevicesByHardwareId(const DeviceSpec& spec) {
    std::vector<DeviceInstance> devices;
    HDEVINFO info = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (info == INVALID_HANDLE_VALUE) {
        return devices;
    }

    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA devInfoData{};
        DWORD requiredSize = 0;
        DWORD regType = 0;

        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiEnumDeviceInfo(info, index, &devInfoData)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) {
                break;
            }
            continue;
        }

        SetupDiGetDeviceRegistryPropertyW(
            info,
            &devInfoData,
            SPDRP_HARDWAREID,
            &regType,
            nullptr,
            0,
            &requiredSize);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || requiredSize == 0) {
            continue;
        }

        std::vector<wchar_t> hardwareIds((requiredSize / sizeof(wchar_t)) + 1, L'\0');
        if (!SetupDiGetDeviceRegistryPropertyW(
                info,
                &devInfoData,
                SPDRP_HARDWAREID,
                &regType,
                reinterpret_cast<PBYTE>(hardwareIds.data()),
                requiredSize,
                nullptr)) {
            continue;
        }

        if (!MultiSzContains(hardwareIds, spec.hardwareId)) {
            continue;
        }

        std::wstring instanceId(MAX_DEVICE_ID_LEN, L'\0');
        if (CM_Get_Device_IDW(devInfoData.DevInst, instanceId.data(), MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
            continue;
        }
        instanceId.resize(wcslen(instanceId.c_str()));

        DeviceInstance instance{};
        instance.instanceId = instanceId;
        instance.status = 0;
        instance.problem = 0;
        instance.hasStatus =
            CM_Get_DevNode_Status(&instance.status, &instance.problem, devInfoData.DevInst, 0) == CR_SUCCESS;
        devices.push_back(instance);
    }

    SetupDiDestroyDeviceInfoList(info);
    return devices;
}

bool UninstallDeviceByInstanceId(
    const std::wstring& instanceId,
    bool* needReboot,
    std::wstring* errorMessage
) {
    HMODULE newdevModule = LoadLibraryW(L"newdev.dll");
    if (newdevModule == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        return false;
    }

    const auto uninstallDevice =
        reinterpret_cast<DiUninstallDeviceFn>(GetProcAddress(newdevModule, "DiUninstallDevice"));
    if (uninstallDevice == nullptr) {
        if (errorMessage != nullptr) {
            *errorMessage = L"newdev.dll 中找不到 DiUninstallDevice";
        }
        FreeLibrary(newdevModule);
        return false;
    }

    HDEVINFO info = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    if (info == INVALID_HANDLE_VALUE) {
        if (errorMessage != nullptr) {
            *errorMessage = GetLastErrorMessage(GetLastError());
        }
        FreeLibrary(newdevModule);
        return false;
    }

    bool removed = false;
    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA devInfoData{};
        std::wstring currentId(MAX_DEVICE_ID_LEN, L'\0');

        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiEnumDeviceInfo(info, index, &devInfoData)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) {
                break;
            }
            continue;
        }

        if (CM_Get_Device_IDW(devInfoData.DevInst, currentId.data(), MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
            continue;
        }
        currentId.resize(wcslen(currentId.c_str()));
        if (!EqualInsensitive(currentId, instanceId)) {
            continue;
        }

        BOOL localNeedReboot = FALSE;
        if (!uninstallDevice(nullptr, info, &devInfoData, 0, &localNeedReboot)) {
            if (errorMessage != nullptr) {
                *errorMessage = GetLastErrorMessage(GetLastError());
            }
            SetupDiDestroyDeviceInfoList(info);
            FreeLibrary(newdevModule);
            return false;
        }

        if (needReboot != nullptr && localNeedReboot != FALSE) {
            *needReboot = true;
        }
        removed = true;
        break;
    }

    SetupDiDestroyDeviceInfoList(info);
    FreeLibrary(newdevModule);
    if (!removed && errorMessage != nullptr) {
        *errorMessage = L"未找到设备实例";
    }
    return removed;
}

int DeviceRank(const DeviceInstance& instance) {
    int rank = 0;

    if (instance.hasStatus && (instance.status & DN_STARTED) != 0) {
        rank += 4;
    }
    if (instance.hasStatus && (instance.status & DN_HAS_PROBLEM) == 0) {
        rank += 2;
    }
    if (instance.problem == 0) {
        rank += 1;
    }

    return rank;
}

size_t ChoosePrimaryDeviceIndex(const std::vector<DeviceInstance>& devices) {
    size_t bestIndex = 0;

    for (size_t index = 1; index < devices.size(); ++index) {
        const int currentRank = DeviceRank(devices[index]);
        const int bestRank = DeviceRank(devices[bestIndex]);

        if (currentRank > bestRank) {
            bestIndex = index;
            continue;
        }
        if (currentRank == bestRank && devices[index].instanceId < devices[bestIndex].instanceId) {
            bestIndex = index;
        }
    }

    return bestIndex;
}

bool CreateRootDevice(const DeviceSpec& spec, std::wstring* createdInstanceId) {
    HDEVINFO info = SetupDiCreateDeviceInfoList(spec.classGuid, nullptr);
    if (info == INVALID_HANDLE_VALUE) {
        LogErrorDevice(
            spec.name,
            L"创建设备信息列表失败：" + GetLastErrorMessage(GetLastError()));
        return false;
    }

    SP_DEVINFO_DATA devInfoData{};
    devInfoData.cbSize = sizeof(devInfoData);

    if (!SetupDiCreateDeviceInfoW(
            info,
            spec.className,
            spec.classGuid,
            spec.name,
            nullptr,
            DICD_GENERATE_ID,
            &devInfoData)) {
        const DWORD error = GetLastError();
        LogErrorDevice(spec.name, L"创建设备失败：" + GetLastErrorMessage(error));
        SetupDiDestroyDeviceInfoList(info);
        return false;
    }

    std::wstring hardwareIds(spec.hardwareId);
    hardwareIds.push_back(L'\0');
    hardwareIds.push_back(L'\0');

    if (!SetupDiSetDeviceRegistryPropertyW(
            info,
            &devInfoData,
            SPDRP_HARDWAREID,
            reinterpret_cast<const BYTE*>(hardwareIds.c_str()),
            static_cast<DWORD>(hardwareIds.size() * sizeof(wchar_t)))) {
        const DWORD error = GetLastError();
        LogErrorDevice(spec.name, L"设置硬件 ID 失败：" + GetLastErrorMessage(error));
        SetupDiDestroyDeviceInfoList(info);
        return false;
    }

    if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, info, &devInfoData)) {
        const DWORD error = GetLastError();
        LogErrorDevice(spec.name, L"注册设备失败：" + GetLastErrorMessage(error));
        SetupDiDestroyDeviceInfoList(info);
        return false;
    }

    if (createdInstanceId != nullptr) {
        std::wstring instanceId(MAX_DEVICE_ID_LEN, L'\0');
        if (CM_Get_Device_IDW(devInfoData.DevInst, instanceId.data(), MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
            instanceId.resize(wcslen(instanceId.c_str()));
            *createdInstanceId = instanceId;
        } else {
            createdInstanceId->clear();
        }
    }

    SetupDiDestroyDeviceInfoList(info);
    return true;
}

bool BindDriverToHardwareId(const DeviceSpec& spec, const fs::path& infPath) {
    BOOL rebootRequired = FALSE;

    if (!UpdateDriverForPlugAndPlayDevicesW(
            nullptr,
            spec.hardwareId,
            infPath.c_str(),
            INSTALLFLAG_FORCE,
            &rebootRequired)) {
        const DWORD error = GetLastError();
        LogErrorDevice(
            spec.name,
            L"绑定驱动失败：" + GetLastErrorMessage(error) + L" — " + infPath.native());
        return false;
    }

    std::wstring message = L"已绑定驱动：" + infPath.native();
    if (rebootRequired != FALSE) {
        message += L"（需要重启）";
    }
    LogInfoDevice(spec.name, message);
    return true;
}

}  // namespace

bool EnsureDriverPackage(const DeviceSpec& spec, const fs::path& infPath) {
    wchar_t publishedInf[MAX_PATH] = {};

    if (!SetupCopyOEMInfW(
            infPath.c_str(),
            nullptr,
            SPOST_PATH,
            SP_COPY_NOOVERWRITE,
            publishedInf,
            ARRAYSIZE(publishedInf),
            nullptr,
            nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS) {
            LogErrorDevice(
                spec.name,
                L"驱动包入库失败：" + GetLastErrorMessage(error) + L" — " + infPath.native());
            return false;
        }

        const std::vector<std::wstring> existing =
            FindPublishedOemInfFileNames(spec, infPath);
        if (!existing.empty()) {
            std::wstring joined = existing.front();
            for (size_t index = 1; index < existing.size(); ++index) {
                joined += L", ";
                joined += existing[index];
            }
            LogInfoDevice(spec.name, L"驱动包已就绪：" + joined);
        } else {
            LogInfoDevice(spec.name, L"驱动包已就绪：" + infPath.native());
        }
        return true;
    }

    LogInfoDevice(spec.name, L"驱动包已就绪：" + std::wstring(publishedInf));
    return true;
}

bool EnsureUniqueDevice(const DeviceSpec& spec, const fs::path& infPath) {
    std::vector<DeviceInstance> devices = EnumerateDevicesByHardwareId(spec);

    if (devices.empty()) {
        std::wstring createdInstanceId;
        if (!CreateRootDevice(spec, &createdInstanceId)) {
            return false;
        }

        if (!BindDriverToHardwareId(spec, infPath)) {
            return false;
        }

        LogInfoDevice(
            spec.name,
            L"设备已创建：" + (createdInstanceId.empty() ? L"（未知实例）" : createdInstanceId));
        return true;
    }

    if (!BindDriverToHardwareId(spec, infPath)) {
        return false;
    }

    const size_t keepIndex = ChoosePrimaryDeviceIndex(devices);
    LogInfoDevice(
        spec.name,
        L"保留设备实例：" + devices[keepIndex].instanceId + L"（共 " +
            std::to_wstring(devices.size()) + L" 个，重复 " +
            std::to_wstring(devices.size() - 1) + L" 个）");

    bool ok = true;
    for (size_t index = 0; index < devices.size(); ++index) {
        if (index == keepIndex) {
            continue;
        }

        bool needReboot = false;
        std::wstring errorMessage;
        if (!UninstallDeviceByInstanceId(devices[index].instanceId, &needReboot, &errorMessage)) {
            LogErrorDevice(
                spec.name,
                L"移除设备失败：" + devices[index].instanceId + L" — " + errorMessage);
            ok = false;
            continue;
        }

        std::wstring message = L"已移除重复设备：" + devices[index].instanceId;
        if (needReboot) {
            message += L"（需要重启）";
        }
        LogInfoDevice(spec.name, message);
    }

    return ok;
}

bool RemoveAllDevices(const DeviceSpec& spec) {
    const std::vector<DeviceInstance> devices = EnumerateDevicesByHardwareId(spec);
    bool ok = true;

    for (const DeviceInstance& device : devices) {
        bool needReboot = false;
        std::wstring errorMessage;
        if (!UninstallDeviceByInstanceId(device.instanceId, &needReboot, &errorMessage)) {
            LogErrorDevice(
                spec.name,
                L"移除设备失败：" + device.instanceId + L" — " + errorMessage);
            ok = false;
            continue;
        }

        std::wstring message = L"已移除设备：" + device.instanceId;
        if (needReboot) {
            message += L"（需要重启）";
        }
        LogInfoDevice(spec.name, message);
    }

    if (devices.empty()) {
        LogInfoDevice(spec.name, L"设备不存在（已跳过）");
    }

    return ok;
}

bool UninstallDriverPackage(const DeviceSpec& spec, const fs::path& infPath) {
    // Never hardcode oemXX.inf. Discover published packages by matching the
    // hardware ID / CatalogFile / package name inside %WINDIR%\INF\oem*.inf.
    const std::vector<std::wstring> publishedNames =
        FindPublishedOemInfFileNames(spec, infPath);
    if (publishedNames.empty()) {
        LogInfoDevice(spec.name, L"驱动包不存在（已跳过）");
        return true;
    }

    bool ok = true;
    for (const std::wstring& oemFileName : publishedNames) {
        // SetupUninstallOEMInf expects the published file name only, e.g. "oem12.inf".
        if (!SetupUninstallOEMInfW(oemFileName.c_str(), SUOI_FORCEDELETE, nullptr)) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_NOT_FOUND) {
                LogInfoDevice(spec.name, L"驱动包不存在（已跳过）：" + oemFileName);
                continue;
            }
            LogErrorDevice(
                spec.name,
                L"卸载驱动包失败：" + GetLastErrorMessage(error) + L" — " + oemFileName);
            ok = false;
            continue;
        }

        LogInfoDevice(spec.name, L"已卸载驱动包：" + oemFileName);
    }

    return ok;
}

}  // namespace devtidy
