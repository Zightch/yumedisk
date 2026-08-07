#include "domain/wait_sync.h"

#include "domain/file_device/device_command.h"
#include "hook/catalog.h"
#include "runtime/observer.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace yddr::winapi {
namespace {

struct IoStatusSnapshot {
    bool valid = false;
    NTSTATUS status = 0;
    ULONG_PTR information = 0;
};

IoStatusSnapshot read_io_status(const IO_STATUS_BLOCK* io_status) noexcept {
    IoStatusSnapshot snapshot{};
    if (io_status == nullptr) {
        return snapshot;
    }
    __try {
        snapshot.valid = true;
        snapshot.status = io_status->Status;
        snapshot.information = io_status->Information;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return IoStatusSnapshot{};
    }
    return snapshot;
}

uint32_t bounded_information(ULONG_PTR information) noexcept {
    return information > std::numeric_limits<uint32_t>::max()
        ? std::numeric_limits<uint32_t>::max()
        : static_cast<uint32_t>(information);
}

HANDLE safe_handle_at(const HANDLE* handles, DWORD index) noexcept {
    if (handles == nullptr) {
        return nullptr;
    }
    __try {
        return handles[index];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool attach_wait_completion(
    Observer& observer,
    YddrWinApiEvent* event,
    HANDLE handle,
    uint64_t end) noexcept {
    if (event == nullptr || handle == nullptr) {
        return false;
    }
    PendingOperation operation{};
    if (!observer.pending().take_wait(
            observer.generation(),
            reinterpret_cast<uintptr_t>(handle),
            &operation)) {
        return false;
    }
    const IoStatusSnapshot io = read_io_status(
        reinterpret_cast<const IO_STATUS_BLOCK*>(operation.key));
    event->flags |= YDDR_WINAPI_EVENT_FLAG_COMPLETION;
    if (io.valid) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    }
    event->related_api = operation.api;
    event->correlation_id = operation.correlation_id;
    event->submitted_qpc = operation.submitted_qpc;
    event->overlapped = operation.key;
    event->requested_bytes = operation.requested_bytes;
    event->completed_bytes = io.valid ? bounded_information(io.information) : 0;
    event->control_code = operation.control_code;
    file_device::apply_device_command(
        event,
        file_device::DeviceCommand{
            operation.device_command,
            operation.has_device_command});
    event->auxiliary = end >= operation.submitted_qpc ? end - operation.submitted_qpc : 0;
    if (io.valid && io.status < 0) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
        event->raw_error = io.status;
    }
    return true;
}

void finish_wait(
    Observer& observer,
    YddrWinApiEvent* event,
    DWORD last_error,
    int wsa_error) noexcept {
    const bool failed = (event->flags & YDDR_WINAPI_EVENT_FLAG_FAILED) != 0;
    event->last_error = last_error;
    event->wsa_error = wsa_error;
    observer.submit(*event, failed);
    observer.leave_hook(last_error, wsa_error);
}

void observe_wait_result(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    DWORD result,
    DWORD milliseconds,
    BOOL alertable,
    DWORD last_error,
    int wsa_error) noexcept {
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        api,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.raw_error = result == WAIT_FAILED ? static_cast<int32_t>(last_error) : 0;
    event.auxiliary = milliseconds;
    event.control_code = alertable;
    if (result == WAIT_FAILED) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (result == WAIT_OBJECT_0) {
        (void)attach_wait_completion(observer, &event, handle, end);
    }
    finish_wait(observer, &event, last_error, wsa_error);
}

} // namespace

DWORD WINAPI hook_wait_for_single_object(HANDLE handle, DWORD milliseconds) noexcept {
    Observer& observer = Observer::instance();
    WaitForSingleObjectFn real = observer.real().wait_for_single_object;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return WAIT_FAILED;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, milliseconds);
    }
    const uint64_t begin = observer.qpc_now();
    const DWORD result = real(handle, milliseconds);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_wait_result(
        observer, YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT, begin, end, handle,
        result, milliseconds, FALSE, last_error, wsa_error);
    return result;
}

DWORD WINAPI hook_wait_for_single_object_ex(
    HANDLE handle,
    DWORD milliseconds,
    BOOL alertable) noexcept {
    Observer& observer = Observer::instance();
    WaitForSingleObjectExFn real = observer.real().wait_for_single_object_ex;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return WAIT_FAILED;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, milliseconds, alertable);
    }
    const uint64_t begin = observer.qpc_now();
    const DWORD result = real(handle, milliseconds, alertable);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_wait_result(
        observer, YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT_EX, begin, end, handle,
        result, milliseconds, alertable, last_error, wsa_error);
    return result;
}

DWORD WINAPI hook_wait_for_multiple_objects(
    DWORD count,
    const HANDLE* handles,
    BOOL wait_all,
    DWORD milliseconds) noexcept {
    Observer& observer = Observer::instance();
    WaitForMultipleObjectsFn real = observer.real().wait_for_multiple_objects;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return WAIT_FAILED;
    }
    if (!observer.try_enter_hook()) {
        return real(count, handles, wait_all, milliseconds);
    }
    const uint64_t begin = observer.qpc_now();
    const DWORD result = real(count, handles, wait_all, milliseconds);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const DWORD index = result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count
        ? result - WAIT_OBJECT_0
        : 0;
    HANDLE completed = result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count
        ? safe_handle_at(handles, index)
        : nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(completed);
    event.return_value = result;
    event.raw_error = result == WAIT_FAILED ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = count;
    event.completed_bytes = completed != nullptr ? 1 : 0;
    event.control_code = wait_all;
    event.auxiliary = milliseconds;
    if (result == WAIT_FAILED) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (completed != nullptr) {
        (void)attach_wait_completion(observer, &event, completed, end);
    }
    finish_wait(observer, &event, last_error, wsa_error);
    return result;
}

DWORD WINAPI hook_wait_for_multiple_objects_ex(
    DWORD count,
    const HANDLE* handles,
    BOOL wait_all,
    DWORD milliseconds,
    BOOL alertable) noexcept {
    Observer& observer = Observer::instance();
    WaitForMultipleObjectsExFn real = observer.real().wait_for_multiple_objects_ex;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return WAIT_FAILED;
    }
    if (!observer.try_enter_hook()) {
        return real(count, handles, wait_all, milliseconds, alertable);
    }
    const uint64_t begin = observer.qpc_now();
    const DWORD result = real(count, handles, wait_all, milliseconds, alertable);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const DWORD index = result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count
        ? result - WAIT_OBJECT_0
        : 0;
    HANDLE completed = result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + count
        ? safe_handle_at(handles, index)
        : nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS_EX,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(completed);
    event.return_value = result;
    event.raw_error = result == WAIT_FAILED ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = count;
    event.completed_bytes = completed != nullptr ? 1 : 0;
    event.control_code = (wait_all != FALSE ? 1u : 0u) | (alertable != FALSE ? 2u : 0u);
    event.auxiliary = milliseconds;
    if (result == WAIT_FAILED) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (completed != nullptr) {
        (void)attach_wait_completion(observer, &event, completed, end);
    }
    finish_wait(observer, &event, last_error, wsa_error);
    return result;
}

VOID WINAPI hook_sleep(DWORD milliseconds) noexcept {
    Observer& observer = Observer::instance();
    SleepFn real = observer.real().sleep;
    if (real == nullptr) {
        return;
    }
    if (!observer.try_enter_hook()) {
        real(milliseconds);
        return;
    }
    const uint64_t begin = observer.qpc_now();
    real(milliseconds);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SLEEP,
        begin,
        end);
    event.return_value = 0;
    event.auxiliary = milliseconds;
    finish_wait(observer, &event, last_error, wsa_error);
}

DWORD WINAPI hook_sleep_ex(DWORD milliseconds, BOOL alertable) noexcept {
    Observer& observer = Observer::instance();
    SleepExFn real = observer.real().sleep_ex;
    if (real == nullptr) {
        return 0;
    }
    if (!observer.try_enter_hook()) {
        return real(milliseconds, alertable);
    }
    const uint64_t begin = observer.qpc_now();
    const DWORD result = real(milliseconds, alertable);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SLEEP_EX,
        begin,
        end);
    event.return_value = result;
    event.control_code = alertable;
    event.auxiliary = milliseconds;
    finish_wait(observer, &event, last_error, wsa_error);
    return result;
}

BOOL WINAPI hook_set_event(HANDLE handle) noexcept {
    Observer& observer = Observer::instance();
    SetEventFn real = observer.real().set_event;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SET_EVENT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_wait(observer, &event, last_error, wsa_error);
    return result;
}

BOOL WINAPI hook_reset_event(HANDLE handle) noexcept {
    Observer& observer = Observer::instance();
    ResetEventFn real = observer.real().reset_event;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_RESET_EVENT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_wait(observer, &event, last_error, wsa_error);
    return result;
}

void register_wait_sync_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_WAIT_HOOK(name, api, field, hook) \
    (void)catalog.add({SystemModule::Kernel, name, api, YDDR_WINAPI_DOMAIN_WAIT_SYNC, \
        function_address(real.field), function_address(&hook)})
    YDDR_WAIT_HOOK("WaitForSingleObject", YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT, wait_for_single_object, hook_wait_for_single_object);
    YDDR_WAIT_HOOK("WaitForSingleObjectEx", YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT_EX, wait_for_single_object_ex, hook_wait_for_single_object_ex);
    YDDR_WAIT_HOOK("WaitForMultipleObjects", YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS, wait_for_multiple_objects, hook_wait_for_multiple_objects);
    YDDR_WAIT_HOOK("WaitForMultipleObjectsEx", YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS_EX, wait_for_multiple_objects_ex, hook_wait_for_multiple_objects_ex);
    YDDR_WAIT_HOOK("Sleep", YDDR_WINAPI_API_SLEEP, sleep, hook_sleep);
    YDDR_WAIT_HOOK("SleepEx", YDDR_WINAPI_API_SLEEP_EX, sleep_ex, hook_sleep_ex);
    YDDR_WAIT_HOOK("SetEvent", YDDR_WINAPI_API_SET_EVENT, set_event, hook_set_event);
    YDDR_WAIT_HOOK("ResetEvent", YDDR_WINAPI_API_RESET_EVENT, reset_event, hook_reset_event);
#undef YDDR_WAIT_HOOK
}

} // namespace yddr::winapi
