#pragma once

#include <filesystem>
#include <string>

namespace setup_helper {

namespace fs = std::filesystem;

bool LooksLikeProductAppDir(const fs::path& appDir);

bool RegisterProtocol(const fs::path& clientExe);
bool UnregisterProtocol();

// Cleans product residue: protocol (if ours), drivers/certs via package-root or purge.
// Does not delete application files under appDir (Inno owns file lifetime).
bool Preclean(const fs::path& appDir);

bool Configure(const fs::path& appDir);
bool Unconfigure(const fs::path& appDir);

}  // namespace setup_helper
