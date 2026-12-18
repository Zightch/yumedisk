#include "device_ops/device_ops.h"

#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <newdev.h>
#include <setupapi.h>

#include <vector>

#ifdef __MINGW32__
// MinGW 的 setupapi.h 漏了这个导出声明，但 libsetupapi 里有实现。
extern "C" BOOL WINAPI SetupGetInfDriverStoreLocationW(
    PCWSTR FileName,
    PSP_ALTPLATFORM_INFO AlternatePlatformInfo,
    PCWSTR LocaleName,
    PWSTR ReturnBuffer,
    DWORD ReturnBufferSize,
    PDWORD RequiredSize);
#endif

namespace devtidy {

namespace {

bool ReadInfIdentity(const fs::path& path, SP_ORIGINAL_FILE_INFO_W* original) {
    DWORD size = 0;
    if (!SetupGetInfInformationW(path.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE,
            nullptr, 0, &size) || size < sizeof(SP_INF_INFORMATION)) {
        return false;
    }
    std::vector<BYTE> buffer(size);
    auto* info = reinterpret_cast<PSP_INF_INFORMATION>(buffer.data());
    original->cbSize = sizeof(*original);
    return SetupGetInfInformationW(path.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE,
               info, size, nullptr) &&
        SetupQueryInfOriginalFileInformationW(info, 0, nullptr, original);
}

bool CollectPublishedPackages(std::vector<std::wstring>* names, const fs::path& backup = {},
                              const std::wstring& bound = {}) {
    wchar_t windows[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        LogError(L"读取 Windows 目录失败");
        return false;
    }

    std::error_code ec;
    fs::directory_iterator it(fs::path(windows) / L"INF", ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path& path = it->path();
        const auto stem = path.stem().native();
        if (stem.size() < 4 || !EqualInsensitive(stem.substr(0, 3), L"oem") ||
            stem.find_first_not_of(L"0123456789", 3) != std::wstring::npos ||
            !EqualInsensitive(path.extension().native(), L".inf")) {
            continue;
        }
        SP_ORIGINAL_FILE_INFO_W original{};
        if (!ReadInfIdentity(path, &original)) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND) {
                continue;
            }
            LogError(L"读取 INF 标识失败：" + path.native() + L" — " + GetLastErrorMessage(error));
            return false;
        }
        for (const auto& spec : kDriverPackages) {
            if (EqualInsensitive(original.OriginalInfName, spec.infFileName) &&
                EqualInsensitive(original.OriginalCatalogName, spec.catalogFileName)) {
                const auto name = path.filename().native();
                if (!backup.empty()) {
                    wchar_t inf[MAX_PATH]{};
                    if (!SetupGetInfDriverStoreLocationW(path.c_str(), nullptr, nullptr,
                            inf, ARRAYSIZE(inf), nullptr)) {
                        LogErrorDevice(spec.name, L"查询 DriverStore 失败：" + GetLastErrorMessage(GetLastError()));
                        return false;
                    }
                    const auto dest = backup / (EqualInsensitive(name, bound) ? L"bound" : name);
                    const auto source = fs::path(inf).parent_path();
                    fs::create_directory(dest);
                    for (const auto& file : spec.files()) {
                        fs::copy_file(source / file, dest / file);
                    }
                }
                names->push_back(name);
                break;
            }
        }
    }
    if (ec) {
        LogError(L"枚举 INF 失败：" + AnsiToWide(ec.message()));
    }
    return !ec;
}

bool EnumerateDevicesByHardwareId(
    const DeviceSpec& spec,
    std::vector<DeviceInstance>* devices,
    bool presentOnly = false,
    std::wstring* binding = nullptr
) {
    devices->clear();
    HDEVINFO info = SetupDiGetClassDevsW(nullptr, nullptr, nullptr,
        DIGCF_ALLCLASSES | (presentOnly ? DIGCF_PRESENT : 0));
    if (info == INVALID_HANDLE_VALUE) {
        LogErrorDevice(spec.name, L"枚举设备失败：" + GetLastErrorMessage(GetLastError()));
        return false;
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
            const DWORD error = GetLastError();
            LogErrorDevice(spec.name, L"枚举设备失败：" + GetLastErrorMessage(error));
            SetupDiDestroyDeviceInfoList(info);
            return false;
        }

        if (!IsEqualGUID(devInfoData.ClassGuid, *spec.classGuid) &&
            !IsEqualGUID(devInfoData.ClassGuid, GUID_NULL)) {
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
        const DWORD error = GetLastError();
        if (error == ERROR_INVALID_DATA || error == ERROR_NO_SUCH_DEVINST) {
            continue;
        }
        if (error != ERROR_INSUFFICIENT_BUFFER || requiredSize == 0) {
            LogErrorDevice(spec.name, L"查询硬件 ID 失败：" + GetLastErrorMessage(error));
            SetupDiDestroyDeviceInfoList(info);
            return false;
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
            if (GetLastError() == ERROR_NO_SUCH_DEVINST) {
                continue;
            }
            LogErrorDevice(spec.name, L"读取硬件 ID 失败：" + GetLastErrorMessage(GetLastError()));
            SetupDiDestroyDeviceInfoList(info);
            return false;
        }

        if (!MultiSzContains(hardwareIds, spec.hardwareId)) {
            continue;
        }

        std::wstring instanceId(MAX_DEVICE_ID_LEN, L'\0');
        if (CM_Get_Device_IDW(devInfoData.DevInst, instanceId.data(), MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
            LogErrorDevice(spec.name, L"读取设备实例 ID 失败");
            SetupDiDestroyDeviceInfoList(info);
            return false;
        }
        instanceId.resize(wcslen(instanceId.c_str()));

        if (binding) {
            wchar_t inf[MAX_PATH]{};
            DEVPROPTYPE type;
            if (!SetupDiGetDevicePropertyW(info, &devInfoData, &DEVPKEY_Device_DriverInfPath,
                    &type, reinterpret_cast<BYTE*>(inf), sizeof(inf), nullptr, 0) ||
                type != DEVPROP_TYPE_STRING || !inf[0] || !binding->empty()) {
                LogErrorDevice(spec.name, L"无法唯一确定当前总线绑定，取消覆盖安装");
                SetupDiDestroyDeviceInfoList(info);
                return false;
            }
            *binding = inf;
        }

        DeviceInstance instance{};
        instance.instanceId = instanceId;
        instance.status = 0;
        instance.problem = 0;
        instance.hasStatus =
            CM_Get_DevNode_Status(&instance.status, &instance.problem, devInfoData.DevInst, 0) == CR_SUCCESS;
        devices->push_back(instance);
    }

    SetupDiDestroyDeviceInfoList(info);
    return true;
}

bool RemoveDevice(const DeviceSpec& spec, const std::wstring& id) {
    // DiUninstallDevice handles live devices. A disconnected child has no
    // live stack; remove only a confirmed phantom with the exact hardware ID.
    DEVINST node = 0;
    auto* instance = const_cast<wchar_t*>(id.c_str());
    if (spec.busChild && CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) == CR_NO_SUCH_DEVNODE) {
        CONFIGRET cr = CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_PHANTOM);
        if (cr == CR_NO_SUCH_DEVNODE) {
            return true;
        }
        ULONG status = 0, problem = 0;
        if (cr == CR_SUCCESS && CM_Get_DevNode_Status(&status, &problem, node, 0) == CR_NO_SUCH_DEVNODE) {
            cr = CM_Uninstall_DevNode(node, 0);
            if (cr == CR_SUCCESS || cr == CR_NO_SUCH_DEVNODE) {
                return true;
            }
        }
        LogErrorDevice(spec.name, L"断开节点清理失败：" + id + L" CM=" + std::to_wstring(cr));
        return false;
    }
    HDEVINFO info = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (info == INVALID_HANDLE_VALUE) {
        LogErrorDevice(spec.name, GetLastErrorMessage(GetLastError()));
        return false;
    }
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    BOOL reboot = FALSE;
    const bool opened = SetupDiOpenDeviceInfoW(info, id.c_str(), nullptr, 0, &data);
    HMODULE newdev = LoadLibraryW(L"newdev.dll");
    using DiUninstallDeviceFn = BOOL(WINAPI*)(HWND, HDEVINFO, PSP_DEVINFO_DATA, DWORD, PBOOL);
    auto uninstallDevice = newdev == nullptr ? nullptr :
        reinterpret_cast<DiUninstallDeviceFn>(GetProcAddress(newdev, "DiUninstallDevice"));
    if (uninstallDevice == nullptr) {
        const DWORD error = GetLastError();
        if (newdev != nullptr) {
            FreeLibrary(newdev);
        }
        SetupDiDestroyDeviceInfoList(info);
        LogErrorDevice(spec.name, L"无法加载 DiUninstallDevice：" + GetLastErrorMessage(error));
        return false;
    }
    const bool removed = opened && uninstallDevice(nullptr, info, &data, 0, &reboot);
    const DWORD error = removed ? ERROR_SUCCESS : GetLastError();
    FreeLibrary(newdev);
    SetupDiDestroyDeviceInfoList(info);
    if (!removed && error != ERROR_NO_SUCH_DEVINST) {
        LogErrorDevice(spec.name, L"移除失败：" + id + L" — " + GetLastErrorMessage(error));
        return false;
    }
    if (reboot) {
        LogErrorDevice(spec.name, L"移除设备需要重启，请重启后重试：" + id);
        return false;
    }
    return true;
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
        LogErrorDevice(spec.name, L"绑定需要重启，驱动尚未就绪");
        return false;
    }
    LogInfoDevice(spec.name, message);
    return true;
}

}  // namespace

bool EnsureDriverPackage(const DriverPackageSpec& spec, const fs::path& infPath,
                         std::vector<std::wstring>* added) {
    wchar_t published[MAX_PATH]{};
    if (SetupCopyOEMInfW(infPath.c_str(), nullptr, SPOST_PATH, SP_COPY_NOOVERWRITE,
            published, ARRAYSIZE(published), nullptr, nullptr)) {
        added->push_back(fs::path(published).filename().native());
    } else {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS || !published[0]) {
            LogErrorDevice(spec.name, L"驱动包入库失败：" + GetLastErrorMessage(error) +
                L" — " + infPath.native());
            return false;
        }
    }
    LogInfoDevice(spec.name, L"驱动包已就绪：" + std::wstring(published));
    return true;
}

bool EnsureUniqueDevice(const DeviceSpec& spec, const fs::path& infPath) {
    std::vector<DeviceInstance> devices;
    if (!EnumerateDevicesByHardwareId(spec, &devices, true)) {
        return false;
    }

    if (devices.empty()) {
        std::wstring createdInstanceId;
        if (!CreateRootDevice(spec, &createdInstanceId)) {
            return false;
        }

        if (!BindDriverToHardwareId(spec, infPath)) {
            if (!createdInstanceId.empty()) {
                RemoveDevice(spec, createdInstanceId);
            }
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

        ok = RemoveDevice(spec, devices[index].instanceId) && ok;
    }
    return ok;
}

bool RemoveAllDevices(const DeviceSpec& spec) {
    std::vector<DeviceInstance> devices;
    if (!EnumerateDevicesByHardwareId(spec, &devices)) {
        return false;
    }
    bool ok = true;

    for (const auto& device : devices) {
        ok = RemoveDevice(spec, device.instanceId) && ok;
    }
    LogInfoDevice(spec.name, L"匹配设备数：" + std::to_wstring(devices.size()));
    if (!devices.empty() && (!EnumerateDevicesByHardwareId(spec, &devices) || !devices.empty())) {
        LogErrorDevice(spec.name, L"设备移除后复查失败");
        return false;
    }
    return ok;
}

bool RemovePublishedPackages(const std::vector<std::wstring>& names) {
    bool ok = true;
    for (const auto& name : names) {
        if (SetupUninstallOEMInfW(name.c_str(), 0, nullptr)) {
            LogInfo(L"已卸载驱动包：" + name);
            continue;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_NOT_FOUND) {
            LogError(L"卸载驱动包失败：" + name + L" — " + GetLastErrorMessage(error));
            ok = false;
        }
    }
    return ok;
}

bool BackupDriverPackages(const fs::path& backup) {
    std::wstring bound;
    std::vector<DeviceInstance> devices;
    std::vector<std::wstring> names;
    fs::create_directory(backup);
    if (!EnumerateDevicesByHardwareId(kKmdfDevice, &devices, true, &bound) ||
        !CollectPublishedPackages(&names, backup, bound)) {
        return false;
    }
    if (!bound.empty() && !fs::exists(backup / L"bound")) {
        LogError(L"当前总线绑定不在已识别的驱动包中");
        return false;
    }
    return true;
}

bool RestoreDriverPackages(const fs::path& backup) {
    std::vector<std::wstring> added;
    fs::path binding;
    bool ok = true;
    for (const auto& entry : fs::directory_iterator(backup)) {
        for (const auto& spec : kDriverPackages) {
            const auto inf = entry.path() / spec.infFileName;
            if (!fs::is_regular_file(inf)) {
                continue;
            }
            ok = EnsureDriverPackage(spec, inf, &added) && ok;
            if (spec.root && entry.path().filename() == L"bound") {
                binding = inf;
            }
        }
    }
    if (fs::exists(backup / L"bound")) {
        ok = !binding.empty() && EnsureUniqueDevice(kKmdfDevice, binding) && ok;
    }
    return ok;
}

bool RemoveAllDriverPackages() {
    std::vector<std::wstring> names;
    return CollectPublishedPackages(&names) && RemovePublishedPackages(names);
}

}  // namespace devtidy
