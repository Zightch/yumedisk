#pragma once

#include "common/common.h"

namespace devtidy {

bool EnsureDriverPackage(const DriverPackageSpec& spec, const fs::path& infPath,
                         std::vector<std::wstring>* added);
bool RemovePublishedPackages(const std::vector<std::wstring>& names);
bool RemoveAllDriverPackages();
bool RemoveDriverServices();
bool BackupDriverPackages(const fs::path& backup);
bool RestoreDriverPackages(const fs::path& backup);
bool EnsureUniqueDevice(const DeviceSpec& spec, const fs::path& infPath);
bool RemoveAllDevices(const DeviceSpec& spec);

}  // namespace devtidy
