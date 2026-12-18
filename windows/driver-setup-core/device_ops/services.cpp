#include "device_ops/device_ops.h"

#include <memory>

namespace devtidy {
namespace {

using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>;

// Only the product's own DIRID 13 service image, or the legacy drivers path.
bool IsProductImage(const DriverPackageSpec& spec, const wchar_t* binary) {
    const fs::path image(binary);
    if (!EqualInsensitive(image.filename().native(), std::wstring(spec.name) + L".sys")) {
        return false;
    }
    const auto dir = image.parent_path();
    if (EqualInsensitive(dir.native(), L"\\SystemRoot\\System32\\drivers")) {
        return true;
    }
    const std::wstring prefix = std::wstring(spec.infFileName) + L"_";
    return EqualInsensitive(dir.parent_path().native(),
               L"\\SystemRoot\\System32\\DriverStore\\FileRepository") &&
           EqualInsensitive(dir.filename().native().substr(0, prefix.size()), prefix);
}

// Closing our handle does not imply that SCM has released its last reference.
bool WaitForDeletion(SC_HANDLE manager, const wchar_t* name) {
    const auto deadline = GetTickCount64() + 5000;
    const auto key = std::wstring(L"SYSTEM\\CurrentControlSet\\Services\\") + name;
    for (;;) {
        ServiceHandle probe(OpenServiceW(manager, name, SERVICE_QUERY_STATUS), CloseServiceHandle);
        const DWORD error = probe ? ERROR_SUCCESS : GetLastError();
        probe.reset();
        HKEY registry = nullptr;
        const LONG status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_READ, &registry);
        if (registry) {
            RegCloseKey(registry);
        }
        if (error == ERROR_SERVICE_DOES_NOT_EXIST && status == ERROR_FILE_NOT_FOUND) {
            return true;
        }
        if (GetTickCount64() >= deadline || (error && error != ERROR_SERVICE_MARKED_FOR_DELETE &&
                error != ERROR_SERVICE_DOES_NOT_EXIST)) {
            LogErrorDevice(name, L"服务未完全移除，请关闭占用程序或重启后重试。SCM=" +
                std::to_wstring(error) + L" Registry=" + std::to_wstring(status));
            return false;
        }
        Sleep(50);
    }
}

bool RemoveService(SC_HANDLE manager, const DriverPackageSpec& spec) {
    auto fail = [&](DWORD error) {
        LogErrorDevice(spec.name, L"清理服务失败：" + GetLastErrorMessage(error));
        return false;
    };
    ServiceHandle service(OpenServiceW(manager, spec.name,
        SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | DELETE), CloseServiceHandle);
    if (!service) {
        const DWORD error = GetLastError();
        if (error == ERROR_SERVICE_MARKED_FOR_DELETE || error == ERROR_SERVICE_DOES_NOT_EXIST) {
            return WaitForDeletion(manager, spec.name);
        }
        return fail(error);
    }
    DWORD needed = 0;
    std::vector<BYTE> buffer(8192); // QueryServiceConfigW maximum
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    SERVICE_STATUS state{};
    if (!QueryServiceConfigW(service.get(), config, static_cast<DWORD>(buffer.size()), &needed) ||
        !QueryServiceStatus(service.get(), &state)) {
        return fail(GetLastError());
    }
    if (config->dwServiceType != SERVICE_KERNEL_DRIVER ||
        !IsProductImage(spec, config->lpBinaryPathName)) {
        LogErrorDevice(spec.name, L"服务类型或映像路径不匹配，保留该服务");
        return false;
    }
    const auto deadline = GetTickCount64() + 3000;
    while (state.dwCurrentState == SERVICE_STOP_PENDING && GetTickCount64() < deadline) {
        Sleep(50);
        if (!QueryServiceStatus(service.get(), &state)) {
            return fail(GetLastError());
        }
    }
    if (state.dwCurrentState != SERVICE_STOPPED) {
        LogErrorDevice(spec.name, L"驱动仍在运行，请重启后重试");
        return false;
    }
    if (!DeleteService(service.get()) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) {
        return fail(GetLastError());
    }
    service.reset();
    return WaitForDeletion(manager, spec.name);
}

}  // namespace

bool RemoveDriverServices() {
    ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), CloseServiceHandle);
    if (!manager) {
        LogError(L"打开服务管理器失败：" + GetLastErrorMessage(GetLastError()));
        return false;
    }
    bool ok = true;
    for (const auto& spec : kDriverPackages) {
        if (!spec.optional) {
            ok = RemoveService(manager.get(), spec) && ok;
        }
    }
    return ok;
}

}  // namespace devtidy
