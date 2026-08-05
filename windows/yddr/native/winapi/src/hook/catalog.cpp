#include "hook/catalog.h"

#include "domain/registration.h"
#include "runtime/real_apis.h"

#include <cstring>

namespace yddr::winapi {
namespace {

bool starts_with_case_insensitive(const char* value, const char* prefix) noexcept {
    if (value == nullptr || prefix == nullptr) {
        return false;
    }
    const size_t prefix_length = std::strlen(prefix);
    return _strnicmp(value, prefix, prefix_length) == 0;
}

} // namespace

bool HookCatalog::initialize(RealApis& real) noexcept {
    if (count_ != 0) {
        return false;
    }
    register_error_hooks(*this, real);
    register_network_hooks(*this, real);
    register_file_device_hooks(*this, real);
    register_wait_sync_hooks(*this, real);
    register_thread_process_hooks(*this, real);
    register_module_exception_hooks(*this, real);
    register_memory_time_hooks(*this, real);
    return count_ != 0;
}

bool HookCatalog::add(HookSpec spec) noexcept {
    if (count_ >= specs_.size() || spec.name == nullptr || spec.replacement == nullptr ||
        spec.api == YDDR_WINAPI_API_NONE || spec.domain == YDDR_WINAPI_DOMAIN_UNKNOWN) {
        return false;
    }
    specs_[count_++] = spec;
    return true;
}

const HookSpec* HookCatalog::find(
    const char* imported_module,
    const char* function_name) const noexcept {
    if (imported_module == nullptr || function_name == nullptr) {
        return nullptr;
    }
    for (size_t index = 0; index < count_; ++index) {
        const HookSpec& spec = specs_[index];
        if (module_matches(spec.module, imported_module) &&
            _stricmp(spec.name, function_name) == 0) {
            return &spec;
        }
    }
    return nullptr;
}

const HookSpec* HookCatalog::find_by_original(void* original) const noexcept {
    if (original == nullptr) {
        return nullptr;
    }
    for (size_t index = 0; index < count_; ++index) {
        if (specs_[index].original != nullptr && specs_[index].original == original) {
            return &specs_[index];
        }
    }
    return nullptr;
}

uint16_t HookCatalog::domain_for_api(uint16_t api) const noexcept {
    for (size_t index = 0; index < count_; ++index) {
        if (specs_[index].api == api) {
            return specs_[index].domain;
        }
    }
    return YDDR_WINAPI_DOMAIN_UNKNOWN;
}

size_t HookCatalog::size() const noexcept {
    return count_;
}

bool module_matches(SystemModule expected, const char* imported_module) noexcept {
    if (imported_module == nullptr) {
        return false;
    }
    switch (expected) {
    case SystemModule::Kernel:
        return _stricmp(imported_module, "kernel32.dll") == 0 ||
            _stricmp(imported_module, "kernelbase.dll") == 0 ||
            starts_with_case_insensitive(imported_module, "api-ms-win-core-") ||
            starts_with_case_insensitive(imported_module, "ext-ms-win-");
    case SystemModule::Winsock:
        return _stricmp(imported_module, "ws2_32.dll") == 0 ||
            _stricmp(imported_module, "mswsock.dll") == 0 ||
            starts_with_case_insensitive(imported_module, "api-ms-win-net-");
    case SystemModule::Ntdll:
        return _stricmp(imported_module, "ntdll.dll") == 0;
    default:
        return false;
    }
}

} // namespace yddr::winapi
