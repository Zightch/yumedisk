#include "common/common.h"
#include "workflow/workflow.h"

#include <iostream>

namespace {

void PrintUsage() {
    std::cout
        << "用法：\n"
        << "  devtidy install [--package-root <路径>]\n"
        << "  devtidy uninstall [--package-root <路径>]\n"
        << "  devtidy purge [--package-root <路径>]\n"
        << "\n"
        << "说明：\n"
        << "  install    安装证书（如有）、入库驱动包并创建设备\n"
        << "  uninstall  移除设备、卸载驱动包，并移除包内证书\n"
        << "  purge      按硬件 ID、原始驱动包标识和证书指纹清理，无需源 INF\n"
        << "  --package-root  指定驱动包根目录（默认为程序所在目录）\n";
}

}  // namespace

namespace devtidy {

int RunMain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    fs::path packageRoot;
    RunMode mode = RunMode::Install;
    bool modeSeen = false;

    for (int index = 1; index < argc; ++index) {
        const std::wstring arg = argv[index];
        if (arg == L"install") {
            if (modeSeen) {
                PrintUsage();
                return 1;
            }

            mode = RunMode::Install;
            modeSeen = true;
            continue;
        }
        if (arg == L"uninstall") {
            if (modeSeen) {
                PrintUsage();
                return 1;
            }

            mode = RunMode::Uninstall;
            modeSeen = true;
            continue;
        }
        if (arg == L"purge") {
            if (modeSeen) {
                PrintUsage();
                return 1;
            }

            mode = RunMode::Purge;
            modeSeen = true;
            continue;
        }
        if (arg == L"--package-root") {
            if (index + 1 >= argc) {
                PrintUsage();
                return 1;
            }

            packageRoot = fs::path(argv[++index]);
            continue;
        }
        if (arg == L"--help" || arg == L"-h") {
            PrintUsage();
            return 0;
        }

        PrintUsage();
        return 1;
    }

    if (packageRoot.empty()) {
        packageRoot = GetPackageRootFromExecutable();
    }

    if (packageRoot.empty()) {
        LogError(L"无法解析驱动包根目录。请使用 --package-root <路径> 指定。");
        return 1;
    }

    {
        std::error_code ec;
        const fs::path absoluteRoot = fs::weakly_canonical(packageRoot, ec);
        if (!ec && !absoluteRoot.empty()) {
            packageRoot = absoluteRoot;
        } else {
            packageRoot = fs::absolute(packageRoot, ec);
        }
    }

    LogInfo(L"驱动包目录：" + packageRoot.native());

    bool ok = false;
    switch (mode) {
    case RunMode::Install:
        ok = RunInstall(packageRoot);
        break;
    case RunMode::Uninstall:
        ok = RunUninstall(packageRoot);
        break;
    case RunMode::Purge:
        ok = RunPurge(packageRoot);
        break;
    }

    if (ok) {
        LogInfo(L"完成：成功");
    } else {
        LogError(L"完成：失败");
    }
    return ok ? 0 : 1;
}

}  // namespace devtidy

int wmain(int argc, wchar_t** argv) {
    return devtidy::RunMain(argc, argv);
}
