#pragma once

#include <cstdint>

namespace yddr::winapi {

struct CoveragePolicy final {
    uint16_t classification;
    uint16_t domain;
    uint16_t reason;
};

CoveragePolicy classify_unhooked_api(
    const char* imported_module,
    const char* function_name,
    bool ordinal) noexcept;

} // namespace yddr::winapi
