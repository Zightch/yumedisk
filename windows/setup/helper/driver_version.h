#pragma once

#include <string>

namespace setup_helper {

// Queries the component version reported by the installed YumeDisk control
// device. Returns "none" when no control interface is present, "busy" when
// another process holds the control device open, "unknown" when the interface
// exists but the query fails, otherwise "a.b.c.d".
std::wstring QueryInstalledDriverVersion();

}  // namespace setup_helper
