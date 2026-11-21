#include "product.h"

#include "common/common.h"
#include "workflow/workflow.h"

#include <Windows.h>

#include <cwctype>

namespace setup_helper {

namespace {

constexpr wchar_t kProtocolKey[] = L"Software\\Classes\\yumedisk";
constexpr wchar_t kClientExeName[] = L"tauri-client.exe";

std::wstring ReadRegistryDefault(HKEY root, const wchar_t* subKey) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return {};
    }

    DWORD type = 0;
    DWORD size = 0;
    if (RegQueryValueExW(key, nullptr, nullptr, &type, nullptr, &size) != ERROR_SUCCESS ||
        type != REG_SZ ||
        size < sizeof(wchar_t)) {
        RegCloseKey(key);
        return {};
    }

    std::wstring value(size / sizeof(wchar_t), L'\0');
    const LONG status = RegQueryValueExW(
        key,
        nullptr,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(value.data()),
        &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS) {
        return {};
    }

    while (!value.empty() && value.back() == L'\0') {
        value.pop_back();
    }
    return value;
}

bool WriteRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* name, const std::wstring& value) {
    HKEY key = nullptr;
    DWORD disposition = 0;
    if (RegCreateKeyExW(
            root,
            subKey,
            0,
            nullptr,
            0,
            KEY_WRITE,
            nullptr,
            &key,
            &disposition) != ERROR_SUCCESS) {
        return false;
    }

    const LONG status = RegSetValueExW(
        key,
        name,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool DeleteRegistryTree(HKEY root, const wchar_t* subKey) {
    const LONG status = RegDeleteTreeW(root, subKey);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

bool CommandPointsToClient(const std::wstring& command) {
    if (command.empty()) {
        return false;
    }
    std::wstring lower = command;
    for (wchar_t& ch : lower) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return lower.find(L"tauri-client.exe") != std::wstring::npos;
}

fs::path DriversDir(const fs::path& appDir) {
    return appDir / L"drivers";
}

}  // namespace

bool LooksLikeProductAppDir(const fs::path& appDir) {
    std::error_code ec;
    if (appDir.empty() || !fs::exists(appDir, ec) || !fs::is_directory(appDir, ec)) {
        return false;
    }

    if (fs::exists(appDir / kClientExeName, ec)) {
        return true;
    }

    const fs::path drivers = DriversDir(appDir);
    return fs::exists(drivers / L"YumeDiskSCSI", ec) || fs::exists(drivers / L"YumeDiskKMDF", ec);
}

bool RegisterProtocol(const fs::path& clientExe) {
    std::error_code ec;
    if (!fs::exists(clientExe, ec) || !fs::is_regular_file(clientExe, ec)) {
        devtidy::LogError(L"协议注册失败：客户端不存在 - " + clientExe.native());
        return false;
    }

    const fs::path absoluteExe = fs::weakly_canonical(clientExe, ec);
    const std::wstring exePath = absoluteExe.empty() ? clientExe.native() : absoluteExe.native();
    const std::wstring command = L"\"" + exePath + L"\" \"%1\"";
    const std::wstring icon = L"\"" + exePath + L"\",0";

    if (!WriteRegistryString(HKEY_CURRENT_USER, kProtocolKey, nullptr, L"URL:YumeDisk Protocol") ||
        !WriteRegistryString(HKEY_CURRENT_USER, kProtocolKey, L"URL Protocol", L"") ||
        !WriteRegistryString(HKEY_CURRENT_USER, L"Software\\Classes\\yumedisk\\DefaultIcon", nullptr, icon) ||
        !WriteRegistryString(
            HKEY_CURRENT_USER,
            L"Software\\Classes\\yumedisk\\shell\\open\\command",
            nullptr,
            command)) {
        devtidy::LogError(L"协议注册失败：无法写入 HKCU\\Software\\Classes\\yumedisk");
        return false;
    }

    devtidy::LogInfo(L"已注册 yumedisk:// -> " + command);
    return true;
}

bool UnregisterProtocol() {
    const std::wstring command = ReadRegistryDefault(
        HKEY_CURRENT_USER,
        L"Software\\Classes\\yumedisk\\shell\\open\\command");

    if (command.empty()) {
        devtidy::LogInfo(L"未找到 yumedisk:// 协议注册，跳过");
        return true;
    }

    if (!CommandPointsToClient(command)) {
        devtidy::LogInfo(L"yumedisk:// 指向其他程序，跳过删除：" + command);
        return true;
    }

    if (!DeleteRegistryTree(HKEY_CURRENT_USER, kProtocolKey)) {
        devtidy::LogError(L"删除 yumedisk:// 协议注册失败");
        return false;
    }

    devtidy::LogInfo(L"已删除 yumedisk:// 协议注册");
    return true;
}

bool Preclean(const fs::path& appDir) {
    bool ok = true;

    if (!UnregisterProtocol()) {
        ok = false;
    }

    const fs::path drivers = DriversDir(appDir);
    std::error_code ec;
    if (!appDir.empty() && fs::exists(drivers, ec) && fs::is_directory(drivers, ec)) {
        devtidy::LogInfo(L"预清理：卸载 " + drivers.native());
        if (!devtidy::RunPurge(drivers)) {
            ok = false;
        }
    } else {
        devtidy::LogInfo(L"预清理：按硬件 ID / 证书主题清理残留驱动与证书");
        if (!devtidy::RunPurge(fs::path())) {
            ok = false;
        }
    }

    return ok;
}

bool Configure(const fs::path& appDir) {
    if (!LooksLikeProductAppDir(appDir)) {
        devtidy::LogError(L"configure 失败：不是有效的 YumeDisk 安装目录 - " + appDir.native());
        return false;
    }

    const fs::path drivers = DriversDir(appDir);
    std::error_code ec;
    if (!fs::exists(drivers, ec) || !fs::is_directory(drivers, ec)) {
        devtidy::LogError(L"configure 失败：缺少 drivers 目录 - " + drivers.native());
        return false;
    }

    return devtidy::RunInstall(drivers);
}

bool Unconfigure(const fs::path& appDir) {
    bool ok = true;
    const fs::path drivers = DriversDir(appDir);
    std::error_code ec;

    if (!appDir.empty() && fs::exists(drivers, ec) && fs::is_directory(drivers, ec)) {
        if (!devtidy::RunUninstall(drivers)) {
            ok = false;
        }
    } else {
        devtidy::LogInfo(L"drivers 目录不可用，改为 purge 清理");
        if (!devtidy::RunPurge(fs::path())) {
            ok = false;
        }
    }

    return ok;
}

}  // namespace setup_helper
