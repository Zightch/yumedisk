#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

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
    void scan() noexcept;

    uint32_t hook_count() const noexcept;
    uint32_t module_count() const noexcept;

private:
    bool should_patch(HMODULE module) const noexcept;
    bool track_module(HMODULE module) noexcept;
    bool patch_module(HMODULE module) noexcept;
    bool patch_import(
        void** slot,
        const char* imported_module,
        const char* function_name) noexcept;
    bool patch_ordinal_import(void** slot) noexcept;

    HMODULE observer_module_ = nullptr;
    RealApis* real_ = nullptr;
    std::wstring target_directory_;
    SRWLOCK modules_lock_ = SRWLOCK_INIT;
    std::array<HMODULE, 1024> modules_{};
    std::atomic<uint32_t> hook_count_{0};
    std::atomic<uint32_t> module_count_{0};
};

} // namespace yddr::winapi
