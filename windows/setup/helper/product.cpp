#include "product.h"

#include "common/common.h"
#include "workflow/workflow.h"
#include "certificate_store/certificate_store.h"
#include "device_ops/device_ops.h"
#include "package/package.h"

#include <fstream>

#include <Windows.h>

#include <shellapi.h>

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
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(command.c_str(), &argc);
    if (!argv) {
        return false;
    }
    const fs::path exe(argc > 0 ? argv[0] : L"");
    const bool matches = argc == 2 && exe.is_absolute() &&
        devtidy::EqualInsensitive(exe.filename().native(), kClientExeName) &&
        std::wstring(argv[1]) == L"%1";
    LocalFree(argv);
    return matches;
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

static bool WriteProtocol(const fs::path& clientExe) {
    std::error_code ec;
    const auto previous = ReadRegistryDefault(HKEY_CURRENT_USER,
        L"Software\\Classes\\yumedisk\\shell\\open\\command");
    if ((!previous.empty() && !CommandPointsToClient(previous)) ||
        !devtidy::EqualInsensitive(clientExe.filename().native(), kClientExeName)) {
        devtidy::LogError(L"yumedisk:// 已由其他程序注册");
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
        if (previous.empty() && !DeleteRegistryTree(HKEY_CURRENT_USER, kProtocolKey)) {
            devtidy::LogError(L"回滚协议注册失败");
        }
        devtidy::LogError(L"协议注册失败：无法写入 HKCU\\Software\\Classes\\yumedisk");
        return false;
    }

    devtidy::LogInfo(L"已注册 yumedisk:// -> " + command);
    return true;
}

bool RegisterProtocol(const fs::path& clientExe) {
    std::error_code ec;
    return fs::is_regular_file(clientExe, ec) && WriteProtocol(clientExe);
}

bool UnregisterProtocol() {
    const std::wstring command = ReadRegistryDefault(
        HKEY_CURRENT_USER,
        L"Software\\Classes\\yumedisk\\shell\\open\\command");

    if (command.empty() && ReadRegistryDefault(HKEY_CURRENT_USER, kProtocolKey) != L"URL:YumeDisk Protocol") {
        devtidy::LogInfo(L"未找到 yumedisk:// 协议注册，跳过");
        return true;
    }

    if (!command.empty() && !CommandPointsToClient(command)) {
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

namespace {

// Only files owned by Setup. Never restore or remove user data in the app directory.
void CopyPayload(const fs::path& from, const fs::path& to, bool restore) {
    auto copy = [&](const fs::path& file) {
        if (fs::exists(from / file)) {
            fs::create_directories((to / file).parent_path());
            fs::copy_file(from / file, to / file, fs::copy_options::overwrite_existing);
        } else if (restore && fs::is_regular_file(to / file)) {
            fs::remove(to / file);
        }
    };
    copy(kClientExeName);
    copy(L"setup-helper.exe");
    copy(L"drivers/YumeDiskDriver.cer");
    copy(L"drivers/YumeDiskSCSI/YumeDiskDisk.inf");
    copy(L"drivers/YumeDiskSCSI/YumeDiskDisk.cat");
    for (const auto& spec : devtidy::kDriverPackages) {
        for (const auto& file : spec.files()) {
            copy(fs::path(L"drivers") / spec.name / file);
        }
    }
}

bool Backup(const fs::path& app, const fs::path& dir) {
    if (!fs::create_directory(dir)) {
        return false;
    }
    CopyPayload(app, dir / L"app", false);
    const auto command = ReadRegistryDefault(HKEY_CURRENT_USER,
        L"Software\\Classes\\yumedisk\\shell\\open\\command");
    if (!command.empty()) {
        if (!CommandPointsToClient(command)) {
            devtidy::LogError(L"yumedisk:// 已由其他程序注册");
            return false;
        }
        std::ofstream out(dir / L"protocol", std::ios::binary);
        out.write(reinterpret_cast<const char*>(command.data()), command.size() * sizeof(wchar_t));
        out.close();
        if (!out) {
            return false;
        }
    }
    return devtidy::BackupDriverPackages(dir / L"store") && fs::create_directory(dir / L"ready");
}

bool Apply(const fs::path& app, const fs::path& dir) {
    const auto payload = dir.parent_path() / L"payload";
    devtidy::CertificateSpec oldCert, newCert;
    if (!devtidy::ReadInstalledCertificate(DriversDir(dir / L"app"), &oldCert) ||
        !devtidy::LoadPackageCertificate(DriversDir(payload), &newCert) ||
        !devtidy::SaveTrust(dir / L"old", oldCert)) {
        return false;
    }
    const bool changed = oldCert.hash != newCert.hash;
    if (changed && !newCert.hash.empty() && !devtidy::SaveTrust(dir / L"new", newCert)) {
        return false;
    }
    // From this point Inno must run restore even if the helper exits abnormally.
    return fs::create_directory(dir / L"switching") && devtidy::RemoveDrivers() &&
        Configure(payload) && (!changed || devtidy::RemoveInstalledCertificates(DriversDir(dir / L"app"))) &&
        fs::create_directory(dir / L"registering") && WriteProtocol(app / kClientExeName);
}

bool RestoreProtocol(const fs::path& dir) {
    if (!fs::exists(dir / L"protocol")) {
        return UnregisterProtocol();
    }
    const auto size = fs::file_size(dir / L"protocol");
    std::wstring command(size / sizeof(wchar_t), L'\0');
    std::ifstream in(dir / L"protocol", std::ios::binary);
    if (size % sizeof(wchar_t) || !in.read(reinterpret_cast<char*>(command.data()), size) ||
        !CommandPointsToClient(command)) {
        return false;
    }
    int count = 0;
    auto args = CommandLineToArgvW(command.c_str(), &count);
    if (!args) {
        return false;
    }
    const fs::path exe(args[0]);
    LocalFree(args);
    return WriteProtocol(exe);
}

bool Restore(const fs::path& app, const fs::path& dir) {
    bool ok = true;
    if (fs::exists(dir / L"switching")) {
        ok = devtidy::RemoveDrivers();
        if (fs::exists(dir / L"new")) {
            ok = devtidy::RestoreTrust(dir / L"new") && ok;
        }
        ok = devtidy::RestoreTrust(dir / L"old") && ok;
        ok = devtidy::RestoreDriverPackages(dir / L"store") && ok;
    }
    if (fs::exists(dir / L"copying")) {
        CopyPayload(dir / L"app", app, true);
    }
    if (fs::exists(dir / L"registering")) {
        ok = RestoreProtocol(dir) && ok;
    }
    return ok;
}

}  // namespace

bool RunUpgrade(const std::wstring& action, const fs::path& app, const fs::path& dir) {
    try {
        if (!app.is_absolute() || !dir.is_absolute()) {
            return false;
        }
        if (action == L"backup") {
            return Backup(app, dir);
        }
        if (!fs::is_directory(dir / L"ready")) {
            return false;
        }
        return action == L"apply" ? Apply(app, dir) : action == L"restore" && Restore(app, dir);
    } catch (const fs::filesystem_error& error) {
        devtidy::LogError(L"升级文件操作失败：" + error.path1().native() + L" — " +
            devtidy::AnsiToWide(error.code().message()));
        return false;
    }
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
    return devtidy::RunUninstall(DriversDir(appDir));
}

}  // namespace setup_helper
