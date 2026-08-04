#include "domain/native_io.h"

#include "runtime/observer.h"

#include <cstdint>
#include <limits>

namespace yddr::winapi {
namespace {

constexpr NTSTATUS kStatusPending = static_cast<NTSTATUS>(0x00000103L);
constexpr NTSTATUS kStatusNotImplemented = static_cast<NTSTATUS>(0xC0000002UL);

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

uint32_t bounded_information(ULONG_PTR information) noexcept {
    return information > std::numeric_limits<uint32_t>::max()
        ? std::numeric_limits<uint32_t>::max()
        : static_cast<uint32_t>(information);
}

void observe_native_submission(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    HANDLE completion_event,
    PIO_STATUS_BLOCK io_status_block,
    ULONG length,
    uint64_t auxiliary,
    NTSTATUS status,
    DWORD last_error,
    int wsa_error) noexcept {
    const bool pending = status == kStatusPending;
    const bool failed = status < 0;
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
    event.auxiliary = auxiliary;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (pending && io_status_block != nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
        PendingOperation operation{};
        operation.generation = observer.generation();
        operation.key = reinterpret_cast<uintptr_t>(io_status_block);
        operation.object = reinterpret_cast<uintptr_t>(handle);
        operation.wait_object = reinterpret_cast<uintptr_t>(
            completion_event != nullptr ? completion_event : handle);
        operation.api = api;
        operation.submitted_qpc = begin;
        operation.requested_bytes = length;
        operation.thread_id = GetCurrentThreadId();
        event.correlation_id = observer.pending().add(operation);
        event.submitted_qpc = begin;
    }
    observer.submit(event, failed);
    observer.leave_hook(last_error, wsa_error);
}

} // namespace

NTSTATUS NTAPI hook_nt_read_file(
    HANDLE handle,
    HANDLE event,
    PIO_APC_ROUTINE apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) noexcept {
    Observer& observer = Observer::instance();
    NtReadFileFn real = observer.real().nt_read_file;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(
            handle,
            event,
            apc_routine,
            apc_context,
            io_status_block,
            buffer,
            length,
            byte_offset,
            key);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        handle,
        event,
        apc_routine,
        apc_context,
        io_status_block,
        buffer,
        length,
        byte_offset,
        key);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_native_submission(
        observer,
        YDDR_WINAPI_API_NT_READ_FILE,
        begin,
        end,
        handle,
        event,
        io_status_block,
        length,
        read_offset(byte_offset),
        status,
        last_error,
        wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_write_file(
    HANDLE handle,
    HANDLE event,
    PIO_APC_ROUTINE apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) noexcept {
    Observer& observer = Observer::instance();
    NtWriteFileFn real = observer.real().nt_write_file;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(
            handle,
            event,
            apc_routine,
            apc_context,
            io_status_block,
            buffer,
            length,
            byte_offset,
            key);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        handle,
        event,
        apc_routine,
        apc_context,
        io_status_block,
        buffer,
        length,
        byte_offset,
        key);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_native_submission(
        observer,
        YDDR_WINAPI_API_NT_WRITE_FILE,
        begin,
        end,
        handle,
        event,
        io_status_block,
        length,
        read_offset(byte_offset),
        status,
        last_error,
        wsa_error);
    return status;
}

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
    PendingOperation operation{};
    const bool found = result == WAIT_OBJECT_0 && observer.pending().take_wait(
        observer.generation(),
        reinterpret_cast<uintptr_t>(handle),
        &operation);
    const IoStatusSnapshot io = found
        ? read_io_status(reinterpret_cast<const IO_STATUS_BLOCK*>(operation.key))
        : IoStatusSnapshot{};
    const bool failed = result == WAIT_FAILED || (io.valid && io.status < 0);
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    event.raw_error = result == WAIT_FAILED
        ? static_cast<int32_t>(last_error)
        : (io.valid ? io.status : 0);
    event.auxiliary = milliseconds;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (found) {
        event.flags |=
            YDDR_WINAPI_EVENT_FLAG_COMPLETION | YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
        event.related_api = operation.api;
        event.correlation_id = operation.correlation_id;
        event.submitted_qpc = operation.submitted_qpc;
        event.overlapped = operation.key;
        event.requested_bytes = operation.requested_bytes;
        event.completed_bytes = io.valid ? bounded_information(io.information) : 0;
        event.auxiliary = end >= operation.submitted_qpc
            ? end - operation.submitted_qpc
            : 0;
    }
    observer.submit(event, failed);
    observer.leave_hook(last_error, wsa_error);
    return result;
}

} // namespace yddr::winapi
