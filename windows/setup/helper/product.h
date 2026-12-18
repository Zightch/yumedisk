#pragma once

#include <filesystem>
#include <string>

namespace setup_helper {

namespace fs = std::filesystem;

bool LooksLikeProductAppDir(const fs::path& appDir);

bool RegisterProtocol(const fs::path& clientExe);
bool UnregisterProtocol();

bool RunUpgrade(const std::wstring& action, const fs::path& app, const fs::path& dir);

bool Configure(const fs::path& appDir);
bool Unconfigure(const fs::path& appDir);

}  // namespace setup_helper
