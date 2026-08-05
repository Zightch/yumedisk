#include "domain/module_exception.h"

#include "hook/catalog.h"
#include "runtime/hook_context.h"
#include "runtime/observer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace yddr::winapi {
namespace {

void finish_module_event(
    Observer& observer,
    YddrWinApiEvent* event,
    DWORD last_error,
    int wsa_error,
    bool capture) noexcept {
    event->last_error = last_error;
    event->wsa_error = wsa_error;
    observer.submit(*event, capture);
    observer.leave_hook(last_error, wsa_error);
}

size_t bounded_ansi_length(const ANSI_STRING* string) noexcept {
    if (string == nullptr || string->Buffer == nullptr) {
        return 0;
    }
    __try {
        return std::min<size_t>(string->Length, 127);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void copy_ansi_name(
    const ANSI_STRING* string,
    char* destination,
    size_t capacity) noexcept {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    destination[0] = '\0';
    const size_t length = bounded_ansi_length(string);
    if (length == 0) {
        return;
    }
    __try {
        std::memcpy(destination, string->Buffer, std::min(length, capacity - 1));
        destination[std::min(length, capacity - 1)] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        destination[0] = '\0';
    }
}

} // namespace

HMODULE WINAPI hook_load_library_ex_w(LPCWSTR path, HANDLE file, DWORD flags) noexcept {
    Observer& observer = Observer::instance();
    LoadLibraryExWFn real = observer.real().load_library_ex_w;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(path, file, flags);
    }
    const uint64_t begin = observer.qpc_now();
    HMODULE result = real(path, file, flags);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_LOAD_LIBRARY_EX_W,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(result);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.auxiliary = flags;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    } else {
        observer.record_module(result, 0);
    }
    finish_module_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

BOOL WINAPI hook_free_library(HMODULE module) noexcept {
    Observer& observer = Observer::instance();
    FreeLibraryFn real = observer.real().free_library;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(module);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(module);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_FREE_LIBRARY,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(module);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    } else {
        observer.record_module_unload(module);
    }
    finish_module_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

FARPROC WINAPI hook_get_proc_address(HMODULE module, LPCSTR name) noexcept {
    Observer& observer = Observer::instance();
    GetProcAddressFn real = observer.real().get_proc_address;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (hook_thread_inside() || hook_thread_suppressed()) {
        return real(module, name);
    }
    const bool entered = observer.try_enter_hook();
    const uint64_t begin = observer.qpc_now();
    const FARPROC resolved = real(module, name);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const FARPROC replacement = observer.hooks().resolve_dynamic(
        module,
        name,
        resolved,
        YDDR_WINAPI_COVERAGE_SOURCE_GET_PROC_ADDRESS,
        nullptr);
    const uint64_t end = observer.qpc_now();
    if (!entered) {
        observer.restore_errors(last_error, wsa_error);
        return replacement != nullptr ? replacement : resolved;
    }
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_GET_PROC_ADDRESS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(module);
    event.return_value = reinterpret_cast<int64_t>(resolved);
    event.auxiliary = reinterpret_cast<uint64_t>(replacement);
    event.raw_error = resolved == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.flags |= YDDR_WINAPI_EVENT_FLAG_DYNAMIC_RESOLUTION;
    if (replacement != nullptr && replacement != resolved) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_HOOK_SUBSTITUTED;
    }
    if (resolved == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_module_event(observer, &event, last_error, wsa_error, resolved == nullptr);
    return replacement != nullptr ? replacement : resolved;
}

NTSTATUS NTAPI hook_ldr_get_procedure_address(
    PVOID module,
    PANSI_STRING name,
    ULONG ordinal,
    PVOID* address) noexcept {
    Observer& observer = Observer::instance();
    LdrGetProcedureAddressFn real = observer.real().ldr_get_procedure_address;
    if (real == nullptr) {
        return static_cast<NTSTATUS>(0xC0000002L);
    }
    if (hook_thread_inside() || hook_thread_suppressed()) {
        return real(module, name, ordinal, address);
    }
    const bool entered = observer.try_enter_hook();
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(module, name, ordinal, address);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    PVOID resolved = nullptr;
    if (address != nullptr) {
        __try {
            resolved = *address;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resolved = nullptr;
        }
    }
    char copied_name[128]{};
    copy_ansi_name(name, copied_name, sizeof(copied_name));
    if (copied_name[0] == '\0' && ordinal != 0) {
        (void)std::snprintf(copied_name, sizeof(copied_name), "#%lu", ordinal);
    }
    const FARPROC replacement = observer.hooks().resolve_dynamic(
        reinterpret_cast<HMODULE>(module),
        copied_name,
        reinterpret_cast<FARPROC>(resolved),
        YDDR_WINAPI_COVERAGE_SOURCE_LDR_GET_PROCEDURE_ADDRESS,
        nullptr);
    if (replacement != nullptr && replacement != resolved && address != nullptr) {
        __try {
            *address = reinterpret_cast<PVOID>(replacement);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    const uint64_t end = observer.qpc_now();
    if (!entered) {
        observer.restore_errors(last_error, wsa_error);
        return status;
    }
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_LDR_GET_PROCEDURE_ADDRESS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(module);
    event.return_value = status;
    event.raw_error = status;
    event.auxiliary = reinterpret_cast<uint64_t>(resolved);
    event.flags |= YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS |
        YDDR_WINAPI_EVENT_FLAG_DYNAMIC_RESOLUTION;
    if (replacement != nullptr && replacement != resolved) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_HOOK_SUBSTITUTED;
    }
    if (status < 0) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_module_event(observer, &event, last_error, wsa_error, status < 0);
    return status;
}

PVOID WINAPI hook_add_vectored_exception_handler(
    ULONG first,
    PVECTORED_EXCEPTION_HANDLER handler) noexcept {
    Observer& observer = Observer::instance();
    AddVectoredExceptionHandlerFn real = observer.real().add_vectored_exception_handler;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(first, handler);
    }
    const uint64_t begin = observer.qpc_now();
    PVOID result = real(first, handler);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_ADD_VECTORED_EXCEPTION_HANDLER,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handler);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.auxiliary = first;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_module_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI hook_set_unhandled_exception_filter(
    LPTOP_LEVEL_EXCEPTION_FILTER filter) noexcept {
    Observer& observer = Observer::instance();
    SetUnhandledExceptionFilterFn real = observer.real().set_unhandled_exception_filter;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(filter);
    }
    const uint64_t begin = observer.qpc_now();
    LPTOP_LEVEL_EXCEPTION_FILTER result = real(filter);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SET_UNHANDLED_EXCEPTION_FILTER,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(filter);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.auxiliary = reinterpret_cast<uint64_t>(filter);
    finish_module_event(observer, &event, last_error, wsa_error, false);
    return result;
}

void register_module_exception_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_MODULE_HOOK(module, name, api, domain, field, hook) \
    (void)catalog.add({module, name, api, domain, function_address(real.field), function_address(&hook)})
    YDDR_MODULE_HOOK(SystemModule::Kernel, "LoadLibraryExW", YDDR_WINAPI_API_LOAD_LIBRARY_EX_W, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, load_library_ex_w, hook_load_library_ex_w);
    YDDR_MODULE_HOOK(SystemModule::Kernel, "FreeLibrary", YDDR_WINAPI_API_FREE_LIBRARY, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, free_library, hook_free_library);
    YDDR_MODULE_HOOK(SystemModule::Kernel, "GetProcAddress", YDDR_WINAPI_API_GET_PROC_ADDRESS, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, get_proc_address, hook_get_proc_address);
    YDDR_MODULE_HOOK(SystemModule::Ntdll, "LdrGetProcedureAddress", YDDR_WINAPI_API_LDR_GET_PROCEDURE_ADDRESS, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, ldr_get_procedure_address, hook_ldr_get_procedure_address);
    YDDR_MODULE_HOOK(SystemModule::Kernel, "AddVectoredExceptionHandler", YDDR_WINAPI_API_ADD_VECTORED_EXCEPTION_HANDLER, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, add_vectored_exception_handler, hook_add_vectored_exception_handler);
    YDDR_MODULE_HOOK(SystemModule::Kernel, "SetUnhandledExceptionFilter", YDDR_WINAPI_API_SET_UNHANDLED_EXCEPTION_FILTER, YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION, set_unhandled_exception_filter, hook_set_unhandled_exception_filter);
#undef YDDR_MODULE_HOOK
}

} // namespace yddr::winapi
