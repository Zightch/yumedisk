#include "domain/memory_time.h"

#include "hook/catalog.h"
#include "runtime/observer.h"

namespace yddr::winapi {
namespace {

DWORD safe_read_dword(const DWORD* value) noexcept {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void finish_memory_event(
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

} // namespace

LPVOID WINAPI hook_virtual_alloc(
    LPVOID address,
    SIZE_T bytes,
    DWORD allocation_type,
    DWORD protect) noexcept {
    Observer& observer = Observer::instance();
    VirtualAllocFn real = observer.real().virtual_alloc;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(address, bytes, allocation_type, protect);
    }
    const uint64_t begin = observer.qpc_now();
    LPVOID result = real(address, bytes, allocation_type, protect);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_VIRTUAL_ALLOC,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(result);
    event.overlapped = reinterpret_cast<uint64_t>(address);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = bytes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(bytes);
    event.control_code = allocation_type;
    event.auxiliary = protect;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

BOOL WINAPI hook_virtual_free(LPVOID address, SIZE_T bytes, DWORD free_type) noexcept {
    Observer& observer = Observer::instance();
    VirtualFreeFn real = observer.real().virtual_free;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(address, bytes, free_type);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(address, bytes, free_type);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_VIRTUAL_FREE,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(address);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = bytes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(bytes);
    event.control_code = free_type;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

BOOL WINAPI hook_virtual_protect(
    LPVOID address,
    SIZE_T bytes,
    DWORD protect,
    PDWORD previous) noexcept {
    Observer& observer = Observer::instance();
    VirtualProtectFn real = observer.real().virtual_protect;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(address, bytes, protect, previous);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(address, bytes, protect, previous);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_VIRTUAL_PROTECT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(address);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = bytes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(bytes);
    event.completed_bytes = safe_read_dword(previous);
    event.control_code = protect;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

HANDLE WINAPI hook_create_file_mapping_w(
    HANDLE file,
    LPSECURITY_ATTRIBUTES attributes,
    DWORD protect,
    DWORD maximum_high,
    DWORD maximum_low,
    LPCWSTR name) noexcept {
    Observer& observer = Observer::instance();
    CreateFileMappingWFn real = observer.real().create_file_mapping_w;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(file, attributes, protect, maximum_high, maximum_low, name);
    }
    const uint64_t begin = observer.qpc_now();
    HANDLE result = real(file, attributes, protect, maximum_high, maximum_low, name);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CREATE_FILE_MAPPING_W,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(result);
    event.overlapped = reinterpret_cast<uint64_t>(file);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = maximum_low;
    event.completed_bytes = maximum_high;
    event.control_code = protect;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

LPVOID WINAPI hook_map_view_of_file(
    HANDLE mapping,
    DWORD access,
    DWORD offset_high,
    DWORD offset_low,
    SIZE_T bytes) noexcept {
    Observer& observer = Observer::instance();
    MapViewOfFileFn real = observer.real().map_view_of_file;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(mapping, access, offset_high, offset_low, bytes);
    }
    const uint64_t begin = observer.qpc_now();
    LPVOID result = real(mapping, access, offset_high, offset_low, bytes);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_MAP_VIEW_OF_FILE,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(mapping);
    event.overlapped = reinterpret_cast<uint64_t>(result);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = bytes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(bytes);
    event.control_code = access;
    event.auxiliary = (static_cast<uint64_t>(offset_high) << 32) | offset_low;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

BOOL WINAPI hook_unmap_view_of_file(LPCVOID address) noexcept {
    Observer& observer = Observer::instance();
    UnmapViewOfFileFn real = observer.real().unmap_view_of_file;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(address);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(address);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_UNMAP_VIEW_OF_FILE,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(address);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_memory_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

void register_memory_time_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_MEMORY_HOOK(name, api, field, hook) \
    (void)catalog.add({SystemModule::Kernel, name, api, YDDR_WINAPI_DOMAIN_MEMORY_TIME, \
        function_address(real.field), function_address(&hook)})
    YDDR_MEMORY_HOOK("VirtualAlloc", YDDR_WINAPI_API_VIRTUAL_ALLOC, virtual_alloc, hook_virtual_alloc);
    YDDR_MEMORY_HOOK("VirtualFree", YDDR_WINAPI_API_VIRTUAL_FREE, virtual_free, hook_virtual_free);
    YDDR_MEMORY_HOOK("VirtualProtect", YDDR_WINAPI_API_VIRTUAL_PROTECT, virtual_protect, hook_virtual_protect);
    YDDR_MEMORY_HOOK("CreateFileMappingW", YDDR_WINAPI_API_CREATE_FILE_MAPPING_W, create_file_mapping_w, hook_create_file_mapping_w);
    YDDR_MEMORY_HOOK("MapViewOfFile", YDDR_WINAPI_API_MAP_VIEW_OF_FILE, map_view_of_file, hook_map_view_of_file);
    YDDR_MEMORY_HOOK("UnmapViewOfFile", YDDR_WINAPI_API_UNMAP_VIEW_OF_FILE, unmap_view_of_file, hook_unmap_view_of_file);
#undef YDDR_MEMORY_HOOK
}

} // namespace yddr::winapi
