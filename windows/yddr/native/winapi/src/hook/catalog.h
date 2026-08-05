#pragma once

#include "yddr_winapi.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace yddr::winapi {

struct RealApis;

enum class SystemModule : uint16_t {
    Kernel,
    Winsock,
    Ntdll,
};

struct HookSpec final {
    SystemModule module = SystemModule::Kernel;
    const char* name = nullptr;
    uint16_t api = YDDR_WINAPI_API_NONE;
    uint16_t domain = YDDR_WINAPI_DOMAIN_UNKNOWN;
    void* original = nullptr;
    void* replacement = nullptr;
};

class HookCatalog final {
public:
    static constexpr size_t kCapacity = 96;

    HookCatalog() noexcept = default;

    HookCatalog(const HookCatalog&) = delete;
    HookCatalog& operator=(const HookCatalog&) = delete;

    bool initialize(RealApis& real) noexcept;
    bool add(HookSpec spec) noexcept;

    const HookSpec* find(const char* imported_module, const char* function_name) const noexcept;
    const HookSpec* find_by_original(void* original) const noexcept;
    uint16_t domain_for_api(uint16_t api) const noexcept;
    size_t size() const noexcept;

private:
    std::array<HookSpec, kCapacity> specs_{};
    size_t count_ = 0;
};

bool module_matches(SystemModule expected, const char* imported_module) noexcept;

template <typename Function>
void* function_address(Function function) noexcept {
    return reinterpret_cast<void*>(function);
}

} // namespace yddr::winapi
