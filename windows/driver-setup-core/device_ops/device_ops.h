#pragma once

#include "common/common.h"

namespace devtidy {

bool EnsureDriverPackage(const DeviceSpec& spec, const fs::path& infPath);
// Uninstall published driver packages discovered under %WINDIR%\INF\oem*.inf
// by matching hardware ID / CatalogFile / package name. sourceInfPath is optional hint.
bool UninstallDriverPackage(const DeviceSpec& spec, const fs::path& sourceInfPath);
bool EnsureUniqueDevice(const DeviceSpec& spec, const fs::path& infPath);
bool RemoveAllDevices(const DeviceSpec& spec);

}  // namespace devtidy
