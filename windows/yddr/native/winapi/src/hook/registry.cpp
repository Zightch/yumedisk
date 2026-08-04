#include "hook/registry.h"

#include "domain/error.h"
#include "domain/native_io.h"
#include "domain/winsock.h"
#include "runtime/hook_context.h"
#include "runtime/observer.h"
#include "runtime/real_apis.h"

#include <psapi.h>

#include <algorithm>
#include <cstring>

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

template <typename Function>
void* function_address(Function function) noexcept {
    return reinterpret_cast<void*>(function);
}

bool select_hook(
    const char* name,
    RealApis& real,
    void** original,
    void** replacement) noexcept {
    if (name == nullptr || original == nullptr || replacement == nullptr) {
        return false;
    }
#define YDDR_MATCH_IMPORT(import_name, field, hook) \
    if (_stricmp(name, import_name) == 0) { \
        *original = function_address(real.field); \
        *replacement = function_address(&hook); \
        return *original != nullptr; \
    }
    YDDR_MATCH_IMPORT("recv", recv, hook_recv)
    YDDR_MATCH_IMPORT("send", send, hook_send)
    YDDR_MATCH_IMPORT("WSARecv", wsa_recv, hook_wsa_recv)
    YDDR_MATCH_IMPORT("WSASend", wsa_send, hook_wsa_send)
    YDDR_MATCH_IMPORT(
        "WSAGetOverlappedResult",
        wsa_get_overlapped_result,
        hook_wsa_get_overlapped_result)
    YDDR_MATCH_IMPORT("WSAGetLastError", wsa_get_last_error, hook_wsa_get_last_error)
    YDDR_MATCH_IMPORT("GetLastError", get_last_error, hook_get_last_error)
    YDDR_MATCH_IMPORT("NtReadFile", nt_read_file, hook_nt_read_file)
    YDDR_MATCH_IMPORT("NtWriteFile", nt_write_file, hook_nt_write_file)
    YDDR_MATCH_IMPORT(
        "RtlNtStatusToDosError",
        rtl_nt_status_to_dos_error,
        hook_rtl_nt_status_to_dos_error)
    YDDR_MATCH_IMPORT(
        "WaitForSingleObject",
        wait_for_single_object,
        hook_wait_for_single_object)
#undef YDDR_MATCH_IMPORT
    return false;
}

bool select_hook_by_original(
    void* current,
    RealApis& real,
    void** replacement) noexcept {
    if (current == nullptr || replacement == nullptr) {
        return false;
    }
#define YDDR_MATCH_ORIGINAL(field, hook) \
    if (current == function_address(real.field)) { \
        *replacement = function_address(&hook); \
        return real.field != nullptr; \
    }
    YDDR_MATCH_ORIGINAL(recv, hook_recv)
    YDDR_MATCH_ORIGINAL(send, hook_send)
    YDDR_MATCH_ORIGINAL(wsa_recv, hook_wsa_recv)
    YDDR_MATCH_ORIGINAL(wsa_send, hook_wsa_send)
    YDDR_MATCH_ORIGINAL(wsa_get_overlapped_result, hook_wsa_get_overlapped_result)
    YDDR_MATCH_ORIGINAL(wsa_get_last_error, hook_wsa_get_last_error)
    YDDR_MATCH_ORIGINAL(get_last_error, hook_get_last_error)
    YDDR_MATCH_ORIGINAL(nt_read_file, hook_nt_read_file)
    YDDR_MATCH_ORIGINAL(nt_write_file, hook_nt_write_file)
    YDDR_MATCH_ORIGINAL(rtl_nt_status_to_dos_error, hook_rtl_nt_status_to_dos_error)
    YDDR_MATCH_ORIGINAL(wait_for_single_object, hook_wait_for_single_object)
#undef YDDR_MATCH_ORIGINAL
    return false;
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
            GetCurrentProcess(),
            module,
            &information,
            sizeof(information)) == FALSE) {
        return 0;
    }
    return information.SizeOfImage;
}

} // namespace

bool HookRegistry::initialize(HMODULE observer_module, RealApis* real) noexcept {
    if (observer_module == nullptr || real == nullptr || observer_module_ != nullptr) {
        return false;
    }
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(
        nullptr,
        path,
        static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) {
        return false;
    }
    try {
        target_directory_ = parent_directory(path, length);
    } catch (...) {
        return false;
    }
    if (target_directory_.empty()) {
        return false;
    }
    observer_module_ = observer_module;
    real_ = real;
    return true;
}

void HookRegistry::scan() noexcept {
    if (observer_module_ == nullptr || real_ == nullptr) {
        return;
    }
    ScopedHookSuppression suppression;
    HMODULE modules[1024]{};
    DWORD bytes = 0;
    if (EnumProcessModules(
            GetCurrentProcess(),
            modules,
            static_cast<DWORD>(sizeof(modules)),
            &bytes) == FALSE) {
        return;
    }
    const uint32_t reported = bytes / sizeof(HMODULE);
    module_count_.store(reported, std::memory_order_release);
    const size_t count = std::min<size_t>(reported, std::size(modules));
    for (size_t index = 0; index < count; ++index) {
        HMODULE module = modules[index];
        if (!should_patch(module)) {
            continue;
        }
        if (track_module(module)) {
            Observer::instance().record_module(module, module_image_size(module));
        }
        (void)patch_module(module);
    }
}

uint32_t HookRegistry::hook_count() const noexcept {
    return hook_count_.load(std::memory_order_acquire);
}

uint32_t HookRegistry::module_count() const noexcept {
    return module_count_.load(std::memory_order_acquire);
}

bool HookRegistry::should_patch(HMODULE module) const noexcept {
    if (module == nullptr || module == observer_module_) {
        return false;
    }
    if (module == GetModuleHandleW(nullptr)) {
        return true;
    }
    wchar_t path[32768]{};
    const DWORD length = GetModuleFileNameW(
        module,
        path,
        static_cast<DWORD>(std::size(path)));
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

bool HookRegistry::track_module(HMODULE module) noexcept {
    AcquireSRWLockExclusive(&modules_lock_);
    HMODULE* empty = nullptr;
    for (HMODULE& tracked : modules_) {
        if (tracked == module) {
            ReleaseSRWLockExclusive(&modules_lock_);
            return false;
        }
        if (tracked == nullptr && empty == nullptr) {
            empty = &tracked;
        }
    }
    if (empty != nullptr) {
        *empty = module;
    }
    ReleaseSRWLockExclusive(&modules_lock_);
    return empty != nullptr;
}

bool HookRegistry::patch_module(HMODULE module) noexcept {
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
        auto* imports = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
            base + directory.VirtualAddress);
        bool patched = false;
        const size_t descriptors = directory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        for (size_t descriptor = 0; descriptor < descriptors; ++descriptor) {
            if (imports[descriptor].Name == 0) {
                break;
            }
            if (imports[descriptor].OriginalFirstThunk == 0 ||
                imports[descriptor].FirstThunk == 0) {
                continue;
            }
            const char* imported_module = reinterpret_cast<const char*>(
                base + imports[descriptor].Name);
            auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(
                base + imports[descriptor].OriginalFirstThunk);
            auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA*>(
                base + imports[descriptor].FirstThunk);
            for (size_t thunk = 0;
                thunk < kMaximumImportThunks && names[thunk].u1.AddressOfData != 0;
                 ++thunk) {
                if (IMAGE_SNAP_BY_ORDINAL(names[thunk].u1.Ordinal)) {
                    patched |= patch_ordinal_import(
                        reinterpret_cast<void**>(&addresses[thunk].u1.Function));
                    continue;
                }
                const auto* imported = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + names[thunk].u1.AddressOfData);
                patched |= patch_import(
                    reinterpret_cast<void**>(&addresses[thunk].u1.Function),
                    imported_module,
                    reinterpret_cast<const char*>(imported->Name));
            }
        }
        return patched;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool HookRegistry::patch_import(
    void** slot,
    const char* imported_module,
    const char* function_name) noexcept {
    if (slot == nullptr || function_name == nullptr || real_ == nullptr) {
        return false;
    }
    void* original = nullptr;
    void* replacement = nullptr;
    if (!select_hook(function_name, *real_, &original, &replacement)) {
        return false;
    }
    void* current = *slot;
    if (current == replacement) {
        return false;
    }
    void* imported_original = nullptr;
    if (imported_module != nullptr) {
        HMODULE imported = GetModuleHandleA(imported_module);
        if (imported != nullptr) {
            imported_original = function_address(GetProcAddress(imported, function_name));
        }
    }
    if (current != original && current != imported_original) {
        return false;
    }
    if (!replace_slot(slot, current, replacement)) {
        return false;
    }
    hook_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool HookRegistry::patch_ordinal_import(void** slot) noexcept {
    if (slot == nullptr || real_ == nullptr) {
        return false;
    }
    void* current = *slot;
    void* replacement = nullptr;
    if (!select_hook_by_original(current, *real_, &replacement) || current == replacement) {
        return false;
    }
    // Ordinal imports do not carry a name to validate.  Matching the already-resolved IAT value
    // against our exact RealApis table both identifies the signature and refuses third-party hooks.
    if (!replace_slot(slot, current, replacement)) {
        return false;
    }
    hook_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace yddr::winapi
