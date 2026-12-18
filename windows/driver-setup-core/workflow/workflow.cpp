#include "workflow/workflow.h"

#include "certificate_store/certificate_store.h"
#include "device_ops/device_ops.h"
#include "package/package.h"

namespace devtidy {

// Old uninstallers may leave disconnected children even after the bus and packages are gone.
bool RemoveDrivers() {
    if (!RemoveAllDevices(kKmdfDevice)) {
        return false;
    }
    bool ok = true;
    for (const auto& device : kCleanupDevices) {
        ok = RemoveAllDevices(device) && ok;
    }
    return ok && RemoveAllDriverPackages() && RemoveDriverServices();
}

bool RunInstall(const fs::path& packageRoot) {
    std::vector<const DriverPackageSpec*> packages;
    for (const auto& spec : kDriverPackages) {
        const fs::path dir = packageRoot / spec.name;
        std::error_code ec;
        if (spec.optional && !fs::exists(dir, ec) && !ec) {
            continue;
        }
        for (const auto& file : spec.files()) {
            if (!fs::is_regular_file(dir / file, ec)) {
                LogErrorDevice(spec.name, L"驱动包不完整：" + (dir / file).native());
                return false;
            }
        }
        packages.push_back(&spec);
    }

    CertificateSpec certificate;
    CertificateChanges trust;
    if (!LoadPackageCertificate(packageRoot, &certificate) ||
        !InstallCertificates(certificate, &trust)) {
        return false;
    }

    std::vector<std::wstring> added;
    const DriverPackageSpec* bus = nullptr;
    bool staged = true;
    for (const auto* spec : packages) {
        if (!EnsureDriverPackage(*spec, packageRoot / spec->name / spec->infFileName, &added)) {
            staged = false;
            break;
        }
        if (spec->root) {
            bus = spec;
        }
    }
    if (staged && bus && EnsureUniqueDevice(*bus->root, packageRoot / bus->name / bus->infFileName)) {
        return true;
    }
    LogError(L"安装未完成，回滚本次新增的驱动包和证书");
    if (RemovePublishedPackages(added)) {
        RollbackCertificates(trust);
    }
    return false;
}

bool RunUninstall(const fs::path& packageRoot) {
    return RemoveDrivers() && RemoveInstalledCertificates(packageRoot);
}

bool RunPurge(const fs::path& packageRoot) {
    return RunUninstall(packageRoot);
}

}  // namespace devtidy
