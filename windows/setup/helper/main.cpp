#include "product.h"

#include "common.h"
#include "workflow.h"

#include <iostream>
#include <string>

namespace {

void PrintUsage() {
    std::cout
        << "用法：\n"
        << "  setup-helper preclean --app-dir <路径>\n"
        << "  setup-helper configure --app-dir <路径>\n"
        << "  setup-helper unconfigure --app-dir <路径>\n"
        << "  setup-helper register-protocol --exe <tauri-client路径>\n"
        << "  setup-helper unregister-protocol\n"
        << "  setup-helper purge [--package-root <路径>]\n"
        << "\n"
        << "说明：\n"
        << "  preclean              安装前清理协议/驱动/证书残留（不删除应用文件）\n"
        << "  configure             安装证书与驱动（使用 <app>\\drivers）\n"
        << "  unconfigure           卸载驱动与证书\n"
        << "  register-protocol     按给定 exe 路径注册 yumedisk://\n"
        << "  unregister-protocol   删除本产品的 yumedisk:// 注册\n"
        << "  purge                 强制清理设备与证书（可选 package-root）\n";
}

enum class Command {
    None,
    Preclean,
    Configure,
    Unconfigure,
    RegisterProtocol,
    UnregisterProtocol,
    Purge
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    Command command = Command::None;
    setup_helper::fs::path appDir;
    setup_helper::fs::path clientExe;
    setup_helper::fs::path packageRoot;
    bool packageRootSeen = false;

    for (int index = 1; index < argc; ++index) {
        const std::wstring arg = argv[index];
        auto needValue = [&](const wchar_t* name) -> const wchar_t* {
            if (index + 1 >= argc) {
                devtidy::LogError(std::wstring(L"缺少参数值：") + name);
                PrintUsage();
                return nullptr;
            }
            return argv[++index];
        };

        if (arg == L"preclean") {
            command = Command::Preclean;
            continue;
        }
        if (arg == L"configure") {
            command = Command::Configure;
            continue;
        }
        if (arg == L"unconfigure") {
            command = Command::Unconfigure;
            continue;
        }
        if (arg == L"register-protocol") {
            command = Command::RegisterProtocol;
            continue;
        }
        if (arg == L"unregister-protocol") {
            command = Command::UnregisterProtocol;
            continue;
        }
        if (arg == L"purge") {
            command = Command::Purge;
            continue;
        }
        if (arg == L"--app-dir") {
            const wchar_t* value = needValue(L"--app-dir");
            if (value == nullptr) {
                return 1;
            }
            appDir = value;
            continue;
        }
        if (arg == L"--exe") {
            const wchar_t* value = needValue(L"--exe");
            if (value == nullptr) {
                return 1;
            }
            clientExe = value;
            continue;
        }
        if (arg == L"--package-root") {
            const wchar_t* value = needValue(L"--package-root");
            if (value == nullptr) {
                return 1;
            }
            packageRoot = value;
            packageRootSeen = true;
            continue;
        }
        if (arg == L"--help" || arg == L"-h") {
            PrintUsage();
            return 0;
        }

        devtidy::LogError(L"未知参数：" + arg);
        PrintUsage();
        return 1;
    }

    bool ok = false;
    switch (command) {
    case Command::Preclean:
        if (appDir.empty()) {
            PrintUsage();
            return 1;
        }
        ok = setup_helper::Preclean(appDir);
        break;
    case Command::Configure:
        if (appDir.empty()) {
            PrintUsage();
            return 1;
        }
        ok = setup_helper::Configure(appDir);
        break;
    case Command::Unconfigure:
        if (appDir.empty()) {
            PrintUsage();
            return 1;
        }
        ok = setup_helper::Unconfigure(appDir);
        break;
    case Command::RegisterProtocol:
        if (clientExe.empty()) {
            PrintUsage();
            return 1;
        }
        ok = setup_helper::RegisterProtocol(clientExe);
        break;
    case Command::UnregisterProtocol:
        ok = setup_helper::UnregisterProtocol();
        break;
    case Command::Purge:
        ok = devtidy::RunPurge(packageRootSeen ? packageRoot : setup_helper::fs::path());
        break;
    case Command::None:
    default:
        PrintUsage();
        return 1;
    }

    if (ok) {
        devtidy::LogInfo(L"完成：成功");
        return 0;
    }

    devtidy::LogError(L"完成：失败");
    return 1;
}
