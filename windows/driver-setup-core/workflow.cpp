#include "workflow.h"

#include "certificate_store.h"
#include "device_ops.h"
#include "package.h"

#include <vector>

namespace devtidy {

namespace {

constexpr wchar_t kDriverCertificateSubject[] = L"YumeDisk Driver Certificate";

bool TryCollectInfPaths(const fs::path& packageRoot, std::vector<fs::path>* infPaths) {
    infPaths->clear();
    infPaths->reserve(kDeviceSpecs.size());

    bool ok = true;
    for (const DeviceSpec& spec : kDeviceSpecs) {
        fs::path infPath;
        if (!TryFindSingleInfPath(spec, packageRoot, &infPath)) {
            ok = false;
            infPaths->push_back(fs::path());
            continue;
        }
        infPaths->push_back(infPath);
    }

    return ok;
}

bool DirectoryHasSingleInf(const fs::path& packageDir) {
    std::error_code ec;
    if (!fs::exists(packageDir, ec) || !fs::is_directory(packageDir, ec)) {
        return false;
    }

    size_t count = 0;
    for (const fs::directory_entry& entry : fs::directory_iterator(packageDir, ec)) {
        if (ec) {
            return false;
        }
        if (!entry.is_regular_file(ec) || ec) {
            continue;
        }
        if (EqualInsensitive(entry.path().extension().native(), L".inf")) {
            ++count;
            if (count > 1) {
                return false;
            }
        }
    }

    return count == 1;
}

bool HasValidPackageLayout(const fs::path& packageRoot) {
    std::error_code ec;
    if (packageRoot.empty() || !fs::exists(packageRoot, ec) || !fs::is_directory(packageRoot, ec)) {
        return false;
    }

    for (const DeviceSpec& spec : kDeviceSpecs) {
        if (!DirectoryHasSingleInf(packageRoot / spec.packageDirName)) {
            return false;
        }
    }

    return true;
}

}  // namespace

bool RunInstall(const fs::path& packageRoot) {
    CertificateMode certificateMode = CertificateMode::Release;
    std::vector<CertificateSpec> certificates;
    if (!CollectPackageCertificates(packageRoot, &certificateMode, &certificates)) {
        return false;
    }
    if (certificateMode != CertificateMode::Release && !InstallCertificates(certificates)) {
        return false;
    }

    bool ok = true;
    std::vector<fs::path> infPaths;
    infPaths.reserve(kDeviceSpecs.size());

    for (const DeviceSpec& spec : kDeviceSpecs) {
        fs::path infPath;
        if (!TryFindSingleInfPath(spec, packageRoot, &infPath)) {
            ok = false;
            infPaths.push_back(fs::path());
            continue;
        }
        infPaths.push_back(infPath);

        if (!EnsureDriverPackage(spec, infPath)) {
            ok = false;
        }
    }

    for (size_t index = 0; index < kDeviceSpecs.size(); ++index) {
        if (infPaths[index].empty()) {
            continue;
        }

        if (!EnsureUniqueDevice(kDeviceSpecs[index], infPaths[index])) {
            ok = false;
        }
    }

    return ok;
}

bool RunUninstall(const fs::path& packageRoot) {
    CertificateMode certificateMode = CertificateMode::Release;
    std::vector<CertificateSpec> certificates;
    const bool haveCertificateLayout = CollectPackageCertificates(
        packageRoot,
        &certificateMode,
        &certificates);
    bool ok = true;
    if (!haveCertificateLayout) {
        ok = false;
    }

    for (const DeviceSpec& spec : kDeviceSpecs) {
        if (!RemoveAllDevices(spec)) {
            ok = false;
        }
    }

    std::vector<fs::path> infPaths;
    if (!TryCollectInfPaths(packageRoot, &infPaths)) {
        ok = false;
    }

    for (size_t index = 0; index < kDeviceSpecs.size(); ++index) {
        if (infPaths[index].empty()) {
            continue;
        }

        if (!UninstallDriverPackage(kDeviceSpecs[index], infPaths[index])) {
            ok = false;
        }
    }

    if (haveCertificateLayout &&
        certificateMode != CertificateMode::Release &&
        !RemoveCertificates(certificates)) {
        ok = false;
    }

    return ok;
}

bool RunPurge(const fs::path& packageRoot) {
    bool ok = true;
    const bool validLayout = HasValidPackageLayout(packageRoot);

    CertificateMode certificateMode = CertificateMode::Release;
    std::vector<CertificateSpec> certificates;
    bool haveCer = false;

    if (!packageRoot.empty()) {
        std::error_code ec;
        if (fs::exists(packageRoot, ec) && fs::is_directory(packageRoot, ec)) {
            if (CollectPackageCertificates(packageRoot, &certificateMode, &certificates) &&
                certificateMode == CertificateMode::SelfSigned &&
                !certificates.empty()) {
                haveCer = true;
            }
        }
    }

    if (validLayout) {
        // Same sequence as RunUninstall, using already-collected certificate info when possible.
        for (const DeviceSpec& spec : kDeviceSpecs) {
            if (!RemoveAllDevices(spec)) {
                ok = false;
            }
        }

        std::vector<fs::path> infPaths;
        if (!TryCollectInfPaths(packageRoot, &infPaths)) {
            ok = false;
        }

        for (size_t index = 0; index < kDeviceSpecs.size(); ++index) {
            if (infPaths[index].empty()) {
                continue;
            }
            if (!UninstallDriverPackage(kDeviceSpecs[index], infPaths[index])) {
                ok = false;
            }
        }

        if (haveCer && !RemoveCertificates(certificates)) {
            ok = false;
        }
    } else if (!packageRoot.empty()) {
        LogInfo(L"驱动包布局不完整，将跳过驱动包卸载，继续清理设备与证书");
    }

    // Always also remove devices for both specs.
    for (const DeviceSpec& spec : kDeviceSpecs) {
        if (!RemoveAllDevices(spec)) {
            ok = false;
        }
    }

    if (haveCer) {
        if (!validLayout && !RemoveCertificates(certificates)) {
            ok = false;
        }
    } else if (!RemoveCertificatesBySubject(kDriverCertificateSubject)) {
        ok = false;
    }

    return ok;
}

}  // namespace devtidy
