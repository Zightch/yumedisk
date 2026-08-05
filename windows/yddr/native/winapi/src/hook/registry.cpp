#include "hook/registry.h"

#include "coverage/policy.h"
#include "runtime/hook_context.h"
#include "runtime/observer.h"
#include "runtime/real_apis.h"

#include <psapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace yddr::winapi {
namespace {

constexpr size_t kMaximumImportThunks = 65536;

std::wstring parent_directory(const wchar_t* path, size_t length) {
    if (path == nullptr || length == 0) {
        return {};
    }
    const wchar_t* begin = path;
    const wchar_t* end = path + length;
    const wchar_t* separator = std::find_if(
        std::make_reverse_iterator(end),
        std::make_reverse_iterator(begin),
        [](wchar_t character) { return character == L'\\' || character == L'/'; })
                                   .base();
    if (separator == begin) {
        return {};
    }
    return std::wstring(begin, separator - 1);
}

const wchar_t* basename_start(const wchar_t* path, size_t length) noexcept {
    const wchar_t* result = path;
    for (size_t index = 0; index < length; ++index) {
        if (path[index] == L'\\' || path[index] == L'/') {
            result = path + index + 1;
        }
    }
    return result;
}

uint16_t copy_module_basename(HMODULE module, char* output, size_t capacity) noexcept {
    if (output == nullptr || capacity == 0) {
        return YDDR_WINAPI_COVERAGE_FLAG_NAME_TRUNCATED;
    }
    output[0] = '\0';
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return 0;
    }
    const wchar_t* name = basename_start(path, length);
    const int name_length = static_cast<int>(path + length - name);
    const int required = WideCharToMultiByte(
        CP_UTF8, 0, name, name_length, nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return 0;
    }
    const int writable = static_cast<int>(capacity - 1);
    const int converted = WideCharToMultiByte(
        CP_UTF8,
        0,
        name,
        name_length,
        output,
        std::min(required, writable),
        nullptr,
        nullptr);
    output[converted > 0 ? converted : 0] = '\0';
    return required > writable ? YDDR_WINAPI_COVERAGE_FLAG_NAME_TRUNCATED : 0;
}

uint16_t copy_name(const char* source, char* output, size_t capacity) noexcept {
    if (output == nullptr || capacity == 0) {
        return YDDR_WINAPI_COVERAGE_FLAG_NAME_TRUNCATED;
    }
    output[0] = '\0';
    if (source == nullptr) {
        return 0;
    }
    __try {
        size_t length = 0;
        while (length < capacity && source[length] != '\0') {
            ++length;
        }
        const size_t copied = std::min(length, capacity - 1);
        std::memcpy(output, source, copied);
        output[copied] = '\0';
        return length >= capacity ? YDDR_WINAPI_COVERAGE_FLAG_NAME_TRUNCATED : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        output[0] = '\0';
        return 0;
    }
}

bool replace_slot(void** slot, void* current, void* replacement) noexcept {
    DWORD previous_protection = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous_protection) == FALSE) {
        return false;
    }
    void* exchanged = InterlockedCompareExchangePointer(
        reinterpret_cast<void* volatile*>(slot),
        replacement,
        current);
    DWORD ignored = 0;
    (void)VirtualProtect(slot, sizeof(void*), previous_protection, &ignored);
    if (exchanged != current) {
        return false;
    }
    (void)FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

uint64_t module_image_size(HMODULE module) noexcept {
    MODULEINFO information{};
    if (GetModuleInformation(
            GetCurrentProcess(), module, &information, sizeof(information)) == FALSE) {
        return 0;
    }
    return information.SizeOfImage;
}

bool is_ordinal_name(LPCSTR name) noexcept {
    return reinterpret_cast<uintptr_t>(name) <= UINT16_MAX;
}

const char* export_name_for_ordinal(
    const char* imported_module,
    WORD ordinal) noexcept {
    if (imported_module == nullptr) {
        return nullptr;
    }
    HMODULE module = GetModuleHandleA(imported_module);
    if (module == nullptr) {
        return nullptr;
    }
    auto* base = reinterpret_cast<BYTE*>(module);
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
            return nullptr;
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return nullptr;
        }
        const IMAGE_DATA_DIRECTORY& directory =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (directory.VirtualAddress == 0 || directory.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) {
            return nullptr;
        }
        const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
            base + directory.VirtualAddress);
        if (ordinal < exports->Base ||
            static_cast<DWORD>(ordinal) - exports->Base >= exports->NumberOfFunctions ||
            exports->NumberOfNames > kMaximumImportThunks) {
            return nullptr;
        }
        const DWORD function_index = static_cast<DWORD>(ordinal) - exports->Base;
        const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
        const auto* ordinals = reinterpret_cast<const WORD*>(
            base + exports->AddressOfNameOrdinals);
        for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
            if (static_cast<DWORD>(ordinals[index]) == function_index) {
                return reinterpret_cast<const char*>(base + names[index]);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return nullptr;
}

} // namespace

bool HookRegistry::initialize(HMODULE observer_module, RealApis* real) noexcept {
    if (observer_module == nullptr || real == nullptr || observer_module_ != nullptr) {
        return false;
    }
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return false;
    }
    try {
        target_directory_ = parent_directory(path, length);
    } catch (...) {
        return false;
    }
    if (target_directory_.empty() || !catalog_.initialize(*real)) {
        return false;
    }
    observer_module_ = observer_module;
    real_ = real;
    return true;
}

void HookRegistry::begin_session(uint64_t generation) noexcept {
    coverage_.begin_session(generation);
    scan();
}

void HookRegistry::end_session(uint64_t generation) noexcept {
    coverage_.freeze_session(generation);
}

void HookRegistry::scan() noexcept {
    if (observer_module_ == nullptr || real_ == nullptr) {
        return;
    }
    ScopedHookSuppression suppression;
    HMODULE modules[1024]{};
    DWORD bytes = 0;
    if (EnumProcessModules(
            GetCurrentProcess(), modules, static_cast<DWORD>(sizeof(modules)), &bytes) == FALSE) {
        return;
    }
    const uint32_t reported = bytes / sizeof(HMODULE);
    module_count_.store(reported, std::memory_order_release);
    const size_t count = std::min<size_t>(reported, std::size(modules));
    const uint64_t generation = coverage_.generation();
    for (size_t index = 0; index < count; ++index) {
        HMODULE module = modules[index];
        if (!should_patch(module)) {
            continue;
        }
        const uint64_t image_size = module_image_size(module);
        bool newly_tracked = false;
        const bool report = track_module(module, image_size, generation, &newly_tracked);
        if (newly_tracked || report) {
            Observer::instance().record_module(module, image_size);
        }
        (void)patch_module(module, report);
    }
}

void HookRegistry::module_unloaded(HMODULE module) noexcept {
    if (module == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&modules_lock_);
    for (ModuleState& tracked : modules_) {
        if (tracked.module == module) {
            tracked = ModuleState{};
            break;
        }
    }
    ReleaseSRWLockExclusive(&modules_lock_);
}

FARPROC HookRegistry::resolve_dynamic(
    HMODULE imported_module,
    LPCSTR function_name,
    FARPROC resolved,
    uint16_t source,
    HMODULE product_module) noexcept {
    if (imported_module == nullptr || function_name == nullptr || real_ == nullptr) {
        return resolved;
    }
    char imported_name[YDDR_WINAPI_COVERAGE_IMPORTED_MODULE_BYTES]{};
    char copied_function[YDDR_WINAPI_COVERAGE_FUNCTION_BYTES]{};
    uint16_t flags = copy_module_basename(imported_module, imported_name, sizeof(imported_name));
    bool ordinal = is_ordinal_name(function_name);
    if (ordinal) {
        const auto value = static_cast<unsigned>(reinterpret_cast<uintptr_t>(function_name));
        (void)std::snprintf(copied_function, sizeof(copied_function), "#%u", value);
        flags = static_cast<uint16_t>(flags | YDDR_WINAPI_COVERAGE_FLAG_ORDINAL);
    } else {
        flags = static_cast<uint16_t>(
            flags | copy_name(function_name, copied_function, sizeof(copied_function)));
    }

    const HookSpec* spec = ordinal
        ? catalog_.find_by_original(function_address(resolved))
        : catalog_.find(imported_name, copied_function);
    FARPROC replacement = nullptr;
    uint16_t classification = YDDR_WINAPI_COVERAGE_UNKNOWN;
    uint16_t reason = static_cast<uint16_t>(
        ordinal ? YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_ORDINAL
                : YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_SIGNATURE);
    uint16_t domain = YDDR_WINAPI_DOMAIN_UNKNOWN;
    uint16_t api = YDDR_WINAPI_API_NONE;
    if (spec != nullptr) {
        domain = spec->domain;
        api = spec->api;
        if (spec->original == nullptr) {
            classification = YDDR_WINAPI_COVERAGE_EXCLUDED;
            reason = YDDR_WINAPI_COVERAGE_REASON_API_UNAVAILABLE;
        } else if (resolved != nullptr &&
                   (function_address(resolved) == spec->original ||
                    function_address(resolved) == spec->replacement)) {
            replacement = reinterpret_cast<FARPROC>(spec->replacement);
            classification = YDDR_WINAPI_COVERAGE_HOOKED;
            reason = YDDR_WINAPI_COVERAGE_REASON_DYNAMIC_SUBSTITUTION;
        } else {
            classification = YDDR_WINAPI_COVERAGE_EXCLUDED;
            reason = YDDR_WINAPI_COVERAGE_REASON_THIRD_PARTY_HOOK;
        }
    } else {
        const CoveragePolicy policy = classify_unhooked_api(
            imported_name, copied_function, ordinal);
        classification = policy.classification;
        domain = policy.domain;
        reason = policy.reason;
    }

    HMODULE owner = product_module != nullptr ? product_module : GetModuleHandleW(nullptr);
    YddrWinApiCoverageRecord record{};
    record.source = source;
    record.classification = classification;
    record.domain = domain;
    record.reason = reason;
    record.api = api;
    record.flags = flags;
    record.qpc = Observer::instance().qpc_now();
    record.product_module_base = reinterpret_cast<uint64_t>(owner);
    record.resolved_address = reinterpret_cast<uint64_t>(resolved);
    record.replacement_address = reinterpret_cast<uint64_t>(replacement);
    record.flags = static_cast<uint16_t>(
        record.flags | copy_module_basename(
            owner, record.product_module, sizeof(record.product_module)));
    (void)copy_name(imported_name, record.imported_module, sizeof(record.imported_module));
    (void)copy_name(copied_function, record.function, sizeof(record.function));
    coverage_.add_dynamic(record);
    return replacement != nullptr ? replacement : resolved;
}

uint32_t HookRegistry::query_coverage(YddrWinApiCoverageQuery* query) const noexcept {
    return coverage_.query(query);
}

uint16_t HookRegistry::domain_for_api(uint16_t api) const noexcept {
    return catalog_.domain_for_api(api);
}

uint32_t HookRegistry::hook_count() const noexcept {
    return hook_count_.load(std::memory_order_acquire);
}

uint32_t HookRegistry::module_count() const noexcept {
    return module_count_.load(std::memory_order_acquire);
}

uint64_t HookRegistry::dropped_coverage() const noexcept {
    return coverage_.dropped();
}

uint32_t HookRegistry::coverage_total() const noexcept {
    return coverage_.total();
}

uint32_t HookRegistry::coverage_hooked() const noexcept {
    return coverage_.hooked();
}

uint32_t HookRegistry::coverage_excluded() const noexcept {
    return coverage_.excluded();
}

uint32_t HookRegistry::coverage_unknown() const noexcept {
    return coverage_.unknown();
}

uint32_t HookRegistry::coverage_dynamic() const noexcept {
    return coverage_.dynamic();
}

bool HookRegistry::should_patch(HMODULE module) const noexcept {
    if (module == nullptr || module == observer_module_) {
        return false;
    }
    if (module == GetModuleHandleW(nullptr)) {
        return true;
    }
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return false;
    }
    try {
        const std::wstring directory = parent_directory(path, length);
        return !directory.empty() &&
            _wcsicmp(directory.c_str(), target_directory_.c_str()) == 0;
    } catch (...) {
        return false;
    }
}

bool HookRegistry::track_module(
    HMODULE module,
    uint64_t image_size,
    uint64_t generation,
    bool* newly_tracked) noexcept {
    if (newly_tracked != nullptr) {
        *newly_tracked = false;
    }
    AcquireSRWLockExclusive(&modules_lock_);
    ModuleState* selected = nullptr;
    ModuleState* empty = nullptr;
    for (ModuleState& tracked : modules_) {
        if (tracked.module == module) {
            selected = &tracked;
            break;
        }
        if (tracked.module == nullptr && empty == nullptr) {
            empty = &tracked;
        }
    }
    if (selected == nullptr && empty != nullptr) {
        selected = empty;
        selected->module = module;
        selected->image_size = image_size;
        if (newly_tracked != nullptr) {
            *newly_tracked = true;
        }
    }
    const bool report = selected != nullptr && generation != 0 &&
        selected->reported_generation != generation;
    if (report) {
        selected->reported_generation = generation;
    }
    ReleaseSRWLockExclusive(&modules_lock_);
    return report;
}

bool HookRegistry::patch_module(HMODULE module, bool report) noexcept {
    auto* base = reinterpret_cast<BYTE*>(module);
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
            return false;
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return false;
        }
        const IMAGE_DATA_DIRECTORY& directory =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (directory.VirtualAddress == 0 || directory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
            return false;
        }
        auto* imports = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
        bool patched = false;
        const size_t descriptors = directory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        for (size_t descriptor = 0; descriptor < descriptors; ++descriptor) {
            if (imports[descriptor].Name == 0) {
                break;
            }
            if (imports[descriptor].OriginalFirstThunk == 0 || imports[descriptor].FirstThunk == 0) {
                continue;
            }
            const char* imported_module = reinterpret_cast<const char*>(base + imports[descriptor].Name);
            auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imports[descriptor].OriginalFirstThunk);
            auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imports[descriptor].FirstThunk);
            for (size_t thunk = 0;
                 thunk < kMaximumImportThunks && names[thunk].u1.AddressOfData != 0;
                 ++thunk) {
                if (IMAGE_SNAP_BY_ORDINAL(names[thunk].u1.Ordinal)) {
                    const WORD ordinal = static_cast<WORD>(IMAGE_ORDINAL(names[thunk].u1.Ordinal));
                    const char* exported_name = export_name_for_ordinal(imported_module, ordinal);
                    PatchResult result = exported_name != nullptr
                        ? patch_import(
                              reinterpret_cast<void**>(&addresses[thunk].u1.Function),
                              imported_module,
                              exported_name)
                        : patch_ordinal_import(
                              reinterpret_cast<void**>(&addresses[thunk].u1.Function));
                    patched |= result.patched;
                    if (report) {
                        char ordinal_name[32]{};
                        if (result.spec != nullptr) {
                            (void)copy_name(result.spec->name, ordinal_name, sizeof(ordinal_name));
                        } else if (exported_name != nullptr) {
                            (void)copy_name(exported_name, ordinal_name, sizeof(ordinal_name));
                        } else {
                            (void)std::snprintf(ordinal_name, sizeof(ordinal_name), "#%u", ordinal);
                        }
                        record_import(
                            module,
                            imported_module,
                            ordinal_name,
                            YDDR_WINAPI_COVERAGE_FLAG_ORDINAL,
                            result);
                    }
                    continue;
                }
                const auto* imported = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + names[thunk].u1.AddressOfData);
                const char* function_name = reinterpret_cast<const char*>(imported->Name);
                PatchResult result = patch_import(
                    reinterpret_cast<void**>(&addresses[thunk].u1.Function),
                    imported_module,
                    function_name);
                patched |= result.patched;
                if (report) {
                    record_import(module, imported_module, function_name, 0, result);
                }
            }
        }
        return patched;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

HookRegistry::PatchResult HookRegistry::patch_import(
    void** slot,
    const char* imported_module,
    const char* function_name) noexcept {
    PatchResult result{};
    if (slot == nullptr || imported_module == nullptr || function_name == nullptr || real_ == nullptr) {
        return result;
    }
    result.spec = catalog_.find(imported_module, function_name);
    result.resolved = *slot;
    if (result.spec == nullptr) {
        const CoveragePolicy policy = classify_unhooked_api(imported_module, function_name, false);
        result.classification = policy.classification;
        result.reason = policy.reason;
        return result;
    }
    result.replacement = result.spec->replacement;
    if (result.spec->original == nullptr) {
        result.classification = YDDR_WINAPI_COVERAGE_EXCLUDED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_API_UNAVAILABLE;
        return result;
    }
    if (result.resolved == result.replacement) {
        result.classification = YDDR_WINAPI_COVERAGE_HOOKED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_HOOK_INSTALLED;
        return result;
    }
    void* imported_original = nullptr;
    HMODULE imported = GetModuleHandleA(imported_module);
    if (imported != nullptr && real_->get_proc_address != nullptr) {
        imported_original = function_address(real_->get_proc_address(imported, function_name));
    }
    if (result.resolved != result.spec->original && result.resolved != imported_original) {
        result.classification = YDDR_WINAPI_COVERAGE_EXCLUDED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_THIRD_PARTY_HOOK;
        return result;
    }
    if (!replace_slot(slot, result.resolved, result.replacement)) {
        result.classification = YDDR_WINAPI_COVERAGE_FAILED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_PATCH_FAILED;
        return result;
    }
    result.patched = true;
    result.classification = YDDR_WINAPI_COVERAGE_HOOKED;
    result.reason = YDDR_WINAPI_COVERAGE_REASON_HOOK_INSTALLED;
    hook_count_.fetch_add(1, std::memory_order_relaxed);
    return result;
}

HookRegistry::PatchResult HookRegistry::patch_ordinal_import(void** slot) noexcept {
    PatchResult result{};
    if (slot == nullptr || real_ == nullptr) {
        result.reason = YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_ORDINAL;
        return result;
    }
    result.resolved = *slot;
    result.spec = catalog_.find_by_original(result.resolved);
    if (result.spec == nullptr) {
        result.reason = YDDR_WINAPI_COVERAGE_REASON_UNKNOWN_ORDINAL;
        return result;
    }
    result.replacement = result.spec->replacement;
    if (result.resolved == result.replacement) {
        result.classification = YDDR_WINAPI_COVERAGE_HOOKED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_HOOK_INSTALLED;
        return result;
    }
    if (result.spec->original == nullptr) {
        result.classification = YDDR_WINAPI_COVERAGE_EXCLUDED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_API_UNAVAILABLE;
        return result;
    }
    if (!replace_slot(slot, result.resolved, result.replacement)) {
        result.classification = YDDR_WINAPI_COVERAGE_FAILED;
        result.reason = YDDR_WINAPI_COVERAGE_REASON_PATCH_FAILED;
        return result;
    }
    result.patched = true;
    result.classification = YDDR_WINAPI_COVERAGE_HOOKED;
    result.reason = YDDR_WINAPI_COVERAGE_REASON_HOOK_INSTALLED;
    hook_count_.fetch_add(1, std::memory_order_relaxed);
    return result;
}

void HookRegistry::record_import(
    HMODULE product_module,
    const char* imported_module,
    const char* function_name,
    uint16_t flags,
    const PatchResult& result) noexcept {
    YddrWinApiCoverageRecord record{};
    record.source = YDDR_WINAPI_COVERAGE_SOURCE_IMPORT;
    record.classification = result.classification;
    record.domain = result.spec != nullptr ? result.spec->domain : YDDR_WINAPI_DOMAIN_UNKNOWN;
    record.reason = result.reason;
    record.api = result.spec != nullptr ? result.spec->api : YDDR_WINAPI_API_NONE;
    if (result.spec == nullptr) {
        const CoveragePolicy policy = classify_unhooked_api(
            imported_module,
            function_name,
            (flags & YDDR_WINAPI_COVERAGE_FLAG_ORDINAL) != 0);
        record.domain = policy.domain;
    }
    record.flags = flags;
    record.qpc = Observer::instance().qpc_now();
    record.product_module_base = reinterpret_cast<uint64_t>(product_module);
    record.resolved_address = reinterpret_cast<uint64_t>(result.resolved);
    record.replacement_address = reinterpret_cast<uint64_t>(result.replacement);
    record.flags = static_cast<uint16_t>(
        record.flags | copy_module_basename(
            product_module, record.product_module, sizeof(record.product_module)));
    record.flags = static_cast<uint16_t>(
        record.flags | copy_name(
            imported_module, record.imported_module, sizeof(record.imported_module)));
    record.flags = static_cast<uint16_t>(
        record.flags | copy_name(function_name, record.function, sizeof(record.function)));
    coverage_.add_import(record);
}

} // namespace yddr::winapi
