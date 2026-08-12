#include "domain/file_device/observation.h"

#include "runtime/observer.h"

#include <limits>

namespace yddr::winapi::file_device {
namespace {

constexpr NTSTATUS kStatusPending = static_cast<NTSTATUS>(0x00000103L);
constexpr NTSTATUS kStatusSuccess = static_cast<NTSTATUS>(0x00000000L);
constexpr NTSTATUS kStatusCancelled = static_cast<NTSTATUS>(0xC0000120UL);
constexpr uint32_t kAfdPollControlCode = 0x00012024;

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

uintptr_t overlapped_wait_object(HANDLE handle, const OVERLAPPED* overlapped) noexcept {
    if (overlapped == nullptr) {
        return reinterpret_cast<uintptr_t>(handle);
    }
    __try {
        const uintptr_t event = reinterpret_cast<uintptr_t>(overlapped->hEvent) & ~uintptr_t{1};
        return event != 0 ? event : reinterpret_cast<uintptr_t>(handle);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return reinterpret_cast<uintptr_t>(handle);
    }
}

uint32_t bounded_information(ULONG_PTR information) noexcept {
    return information > std::numeric_limits<uint32_t>::max()
        ? std::numeric_limits<uint32_t>::max()
        : static_cast<uint32_t>(information);
}

bool expected_blocking_read(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    bool synchronous_candidate) noexcept {
    if ((api != YDDR_WINAPI_API_READ_FILE && api != YDDR_WINAPI_API_NT_READ_FILE) ||
        !synchronous_candidate || handle == nullptr || handle == INVALID_HANDLE_VALUE ||
        end < begin || end - begin < observer.qpc_frequency() * 2) {
        return false;
    }
    const DWORD type = GetFileType(handle);
    return type == FILE_TYPE_CHAR || type == FILE_TYPE_PIPE;
}

void add_pending(
    Observer& observer,
    YddrWinApiEvent* event,
    uintptr_t key,
    uintptr_t completion_key,
    uintptr_t object,
    uintptr_t wait_object,
    uint16_t api,
    uint64_t submitted_qpc,
    uint32_t requested_bytes,
    uint32_t control_code,
    DeviceCommand device_command) noexcept {
    if (event == nullptr || key == 0) {
        return;
    }
    PendingOperation operation{};
    operation.generation = observer.generation();
    operation.key = key;
    operation.completion_key = completion_key;
    operation.object = object;
    operation.wait_object = wait_object;
    operation.api = api;
    operation.submitted_qpc = submitted_qpc;
    operation.requested_bytes = requested_bytes;
    operation.control_code = control_code;
    operation.device_command = device_command.value;
    operation.has_device_command = device_command.present;
    operation.thread_id = GetCurrentThreadId();
    event->correlation_id = observer.pending().add(operation);
    event->submitted_qpc = submitted_qpc;
}

} // namespace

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

ULONG safe_read_ulong(const ULONG* value) noexcept {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

ULONG_PTR safe_read_ulong_ptr(const ULONG_PTR* value) noexcept {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

HANDLE safe_read_handle(const HANDLE* value) noexcept {
    if (value == nullptr) {
        return nullptr;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

LPOVERLAPPED safe_read_overlapped(LPOVERLAPPED const* value) noexcept {
    if (value == nullptr) {
        return nullptr;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

uint64_t read_offset(const LARGE_INTEGER* offset) noexcept {
    if (offset == nullptr) {
        return 0;
    }
    __try {
        return static_cast<uint64_t>(offset->QuadPart);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void attach_completion(
    Observer& observer,
    YddrWinApiEvent* event,
    uintptr_t key,
    uint64_t completed_qpc) noexcept {
    if (event == nullptr || key == 0) {
        return;
    }
    PendingOperation operation{};
    if (!observer.pending().take_completion(observer.generation(), key, &operation)) {
        return;
    }
    event->related_api = operation.api;
    event->correlation_id = operation.correlation_id;
    event->submitted_qpc = operation.submitted_qpc;
    event->requested_bytes = operation.requested_bytes;
    event->control_code = operation.control_code;
    apply_device_command(
        event,
        DeviceCommand{operation.device_command, operation.has_device_command});
    event->auxiliary = completed_qpc >= operation.submitted_qpc
        ? completed_qpc - operation.submitted_qpc
        : 0;
    const bool cancelled =
        ((event->flags & YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS) != 0 &&
            event->raw_error == kStatusCancelled) ||
        event->raw_error == static_cast<int32_t>(ERROR_OPERATION_ABORTED);
    const bool expected_afd_poll_cancel =
        operation.api == YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE &&
        operation.control_code == kAfdPollControlCode;
    if (cancelled && (operation.cancellation_requested || expected_afd_poll_cancel)) {
        event->flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
    }
}

void finish_file_event(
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

void observe_win32_submission(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    LPOVERLAPPED overlapped,
    BOOL result,
    DWORD last_error,
    int wsa_error,
    uint32_t requested_bytes,
    uint32_t completed_bytes,
    uint32_t control_code,
    DeviceCommand device_command,
    uint64_t auxiliary) noexcept {
    const bool failed = result == FALSE;
    const bool pending = failed && last_error == ERROR_IO_PENDING && overlapped != nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        api,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = failed ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = requested_bytes;
    event.completed_bytes = completed_bytes;
    event.control_code = control_code;
    apply_device_command(&event, device_command);
    event.auxiliary = auxiliary;
    if (!failed && expected_blocking_read(
            observer,
            api,
            begin,
            end,
            handle,
            overlapped == nullptr)) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
    }
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (pending) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
        add_pending(
            observer,
            &event,
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            overlapped_wait_object(handle, overlapped),
            api,
            begin,
            requested_bytes,
            control_code,
            device_command);
    }
    finish_file_event(observer, &event, last_error, wsa_error, failed && !pending);
}

void observe_native_submission(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    HANDLE completion_event,
    PVOID completion_context,
    bool synchronous_candidate,
    PIO_STATUS_BLOCK io_status_block,
    ULONG length,
    uint32_t control_code,
    DeviceCommand device_command,
    uint64_t auxiliary,
    NTSTATUS status,
    DWORD last_error,
    int wsa_error) noexcept {
    const bool pending = status == kStatusPending;
    const bool failed = status < 0;
    const bool synchronous_afd_completion =
        status == kStatusSuccess && api == YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE &&
        control_code == kAfdPollControlCode && completion_context != nullptr;
    const IoStatusSnapshot io = pending ? IoStatusSnapshot{} : read_io_status(io_status_block);
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        api,
        begin,
        end);
    event.flags = YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    event.object = reinterpret_cast<uint64_t>(handle);
    event.overlapped = reinterpret_cast<uint64_t>(io_status_block);
    event.return_value = status;
    event.raw_error = status;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    event.requested_bytes = length;
    event.completed_bytes = io.valid ? bounded_information(io.information) : 0;
    event.control_code = control_code;
    apply_device_command(&event, device_command);
    event.auxiliary = auxiliary;
    if (!failed && expected_blocking_read(
            observer,
            api,
            begin,
            end,
            handle,
            synchronous_candidate)) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
    }
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if ((pending || synchronous_afd_completion) && io_status_block != nullptr) {
        if (pending) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
        }
        add_pending(
            observer,
            &event,
            reinterpret_cast<uintptr_t>(io_status_block),
            reinterpret_cast<uintptr_t>(completion_context),
            reinterpret_cast<uintptr_t>(handle),
            reinterpret_cast<uintptr_t>(completion_event != nullptr ? completion_event : handle),
            api,
            begin,
            length,
            control_code,
            device_command);
    }
    observer.submit(event, failed);
    observer.leave_hook(last_error, wsa_error);
}

} // namespace yddr::winapi::file_device
