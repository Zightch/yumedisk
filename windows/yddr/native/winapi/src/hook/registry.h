#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "coverage/registry.h"
#include "hook/catalog.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace yddr::winapi {

struct RealApis;

class HookRegistry final {
public:
    HookRegistry() noexcept = default;

    HookRegistry(const HookRegistry&) = delete;
    HookRegistry& operator=(const HookRegistry&) = delete;

    bool initialize(HMODULE observer_module, RealApis* real) noexcept;
    void begin_session(uint64_t generation) noexcept;
    void end_session(uint64_t generation) noexcept;
    void scan() noexcept;
    void module_unloaded(HMODULE module) noexcept;

    FARPROC resolve_dynamic(
        HMODULE imported_module,
        LPCSTR function_name,
        FARPROC resolved,
        uint16_t source,
        HMODULE product_module) noexcept;

    uint32_t query_coverage(YddrWinApiCoverageQuery* query) const noexcept;
    uint16_t domain_for_api(uint16_t api) const noexcept;

    uint32_t hook_count() const noexcept;
    uint32_t module_count() const noexcept;
    uint64_t dropped_coverage() const noexcept;
    uint32_t coverage_total() const noexcept;
    uint32_t coverage_hooked() const noexcept;
    uint32_t coverage_excluded() const noexcept;
    uint32_t coverage_unknown() const noexcept;
    uint32_t coverage_dynamic() const noexcept;

private:
    struct ModuleState {
        HMODULE module = nullptr;
        uint64_t image_size = 0;
        uint64_t reported_generation = 0;
    };

    struct PatchResult {
        const HookSpec* spec = nullptr;
        void* resolved = nullptr;
        void* replacement = nullptr;
        uint16_t classification = YDDR_WINAPI_COVERAGE_UNKNOWN;
        uint16_t reason = YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_SIGNATURE;
        bool patched = false;
    };

    bool should_patch(HMODULE module) const noexcept;
    bool track_module(
        HMODULE module,
        uint64_t image_size,
        uint64_t generation,
        bool* newly_tracked) noexcept;
    bool patch_module(HMODULE module, bool report) noexcept;
    PatchResult patch_import(
        void** slot,
        const char* imported_module,
        const char* function_name) noexcept;
    PatchResult patch_ordinal_import(void** slot) noexcept;
    void record_import(
        HMODULE product_module,
        const char* imported_module,
        const char* function_name,
        uint16_t flags,
        const PatchResult& result) noexcept;

    HMODULE observer_module_ = nullptr;
    RealApis* real_ = nullptr;
    HookCatalog catalog_;
    CoverageRegistry coverage_;
    std::wstring target_directory_;
    SRWLOCK modules_lock_ = SRWLOCK_INIT;
    std::array<ModuleState, 1024> modules_{};
    std::atomic<uint32_t> hook_count_{0};
    std::atomic<uint32_t> module_count_{0};
};

} // namespace yddr::winapi
