#pragma once

#include "common/common.h"

namespace devtidy {

bool RemoveDrivers();
bool RunInstall(const fs::path& packageRoot);
bool RunUninstall(const fs::path& packageRoot);
bool RunPurge(const fs::path& packageRoot);

}  // namespace devtidy
