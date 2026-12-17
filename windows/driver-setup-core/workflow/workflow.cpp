#include "workflow/workflow.h"

#include "certificate_store/certificate_store.h"
#include "device_ops/device_ops.h"
#include "package/package.h"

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

bool DirectoryHasNamedInf(const fs::path& packageDir, const wchar_t* packageDirName) {
    std::error_code ec;
    return fs::is_regular_file(packageDir / (std::wstring(packageDirName) + L".inf"), ec);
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
        if (!DirectoryHasNamedInf(packageRoot / spec.packageDirName, spec.packageDirName) &&
            !DirectoryHasSingleInf(packageRoot / spec.packageDirName)) {
            return false;
        }
    }

    return true;
}

}  // namespace

/* 磁盘策略包不在 kDeviceSpecs 里，卸载/清理时单独按规格把已发布的 oem 包删掉。 */
bool UninstallDiskPolicyPackage(const fs::path& packageRoot) {
    const DeviceSpec diskSpec{
        L"YumeDiskDisk",
        L"SCSI\\DiskZightch_YumeDisk________",
        L"DiskDrive",
        nullptr,
        L"YumeDiskDisk",
        false};
    std::error_code ec;
    fs::path infPath;
    const fs::path candidate =
        packageRoot / diskSpec.packageDirName / L"YumeDiskDisk.inf";
    if (!packageRoot.empty() && fs::is_regular_file(candidate, ec)) {
        infPath = candidate;
    }
    return UninstallDriverPackage(diskSpec, infPath);
}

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

    /*
     * 只有 KMDF 总线需要根设备节点。SCSI 子适配器由 KMDF 在每盘建盘时枚举，
     * 安装阶段只把它的驱动包放进 DriverStore，不创建设备。
     */
    for (size_t index = 0; index < kDeviceSpecs.size(); ++index) {
        if (infPaths[index].empty() || !kDeviceSpecs[index].createDevice) {
            continue;
        }

        if (!EnsureUniqueDevice(kDeviceSpecs[index], infPaths[index])) {
            ok = false;
        }
    }

    /* 磁盘子设备的策略 INF 只入库、不绑定：它匹配的是挂载后才出现的
       SCSI\DiskZightch_YumeDisk________ 设备，首次枚举时由 PnP 自动选用。 */
    const DeviceSpec diskSpec{
        L"YumeDiskDisk",
        L"SCSI\\DiskZightch_YumeDisk________",
        L"DiskDrive",
        nullptr,
        L"YumeDiskDisk",
        false};
    const fs::path diskInfPath =
        packageRoot / diskSpec.packageDirName / L"YumeDiskDisk.inf";
    if (fs::is_regular_file(diskInfPath)) {
        if (!EnsureDriverPackage(diskSpec, diskInfPath)) {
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

    /* 迁移：旧版本用根枚举的 SCSI 设备，升级时一并清掉。 */
    for (const DeviceSpec& spec : kLegacyDeviceSpecs) {
        if (!RemoveAllDevices(spec)) {
            ok = false;
        }
    }

    // Uninstall published oemXX.inf packages discovered from %WINDIR%\INF by
    // hardware ID / CatalogFile / package name. Do not require the original
    // source INF path (and never hardcode oem98/oem99).
    for (const DeviceSpec& spec : kDeviceSpecs) {
        fs::path sourceInfPath;
        std::error_code ec;
        const fs::path candidate =
            packageRoot / spec.packageDirName / (std::wstring(spec.packageDirName) + L".inf");
        if (!packageRoot.empty() && fs::is_regular_file(candidate, ec)) {
            sourceInfPath = candidate;
        }
        if (!UninstallDriverPackage(spec, sourceInfPath)) {
            ok = false;
        }
    }

    if (!UninstallDiskPolicyPackage(packageRoot)) {
        ok = false;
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

    for (const DeviceSpec& spec : kDeviceSpecs) {
        if (!RemoveAllDevices(spec)) {
            ok = false;
        }
    }

    /* 迁移：旧版本用根枚举的 SCSI 设备，升级时一并清掉。 */
    for (const DeviceSpec& spec : kLegacyDeviceSpecs) {
        if (!RemoveAllDevices(spec)) {
            ok = false;
        }
    }

    for (const DeviceSpec& spec : kDeviceSpecs) {
        fs::path sourceInfPath;
        if (validLayout) {
            std::error_code ec;
            const fs::path candidate =
                packageRoot / spec.packageDirName / (std::wstring(spec.packageDirName) + L".inf");
            if (fs::is_regular_file(candidate, ec)) {
                sourceInfPath = candidate;
            }
        }
        if (!UninstallDriverPackage(spec, sourceInfPath)) {
            ok = false;
        }
    }

    if (!UninstallDiskPolicyPackage(packageRoot)) {
        ok = false;
    }

    if (haveCer) {
        if (!RemoveCertificates(certificates)) {
            ok = false;
        }
    } else if (!RemoveCertificatesBySubject(kDriverCertificateSubject)) {
        ok = false;
    }

    return ok;
}

}  // namespace devtidy
