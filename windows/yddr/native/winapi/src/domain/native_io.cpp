#include "domain/native_io.h"

#include "domain/file_device/observation.h"

#include "hook/catalog.h"
#include "runtime/observer.h"

#include <algorithm>
#include <cstdint>

namespace yddr::winapi {
namespace {

constexpr NTSTATUS kStatusSuccess = static_cast<NTSTATUS>(0x00000000L);
constexpr NTSTATUS kStatusNotFound = static_cast<NTSTATUS>(0xC0000225UL);
constexpr uint32_t kAfdPollControlCode = 0x00012024;

} // namespace

using file_device::attach_completion;
using file_device::DeviceCommand;
using file_device::finish_file_event;
using file_device::kStatusNotImplemented;
using file_device::observe_native_submission;
using file_device::observe_win32_submission;
using file_device::read_offset;
using file_device::safe_read_dword;
using file_device::safe_read_handle;
using file_device::safe_read_overlapped;
using file_device::safe_read_ulong;
using file_device::safe_read_ulong_ptr;
using file_device::safe_read_yumedisk_command;

BOOL WINAPI hook_read_file(
    HANDLE handle,
    LPVOID buffer,
    DWORD bytes_to_read,
    LPDWORD bytes_read,
    LPOVERLAPPED overlapped) noexcept {
    Observer& observer = Observer::instance();
    ReadFileFn real = observer.real().read_file;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, buffer, bytes_to_read, bytes_read, overlapped);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle, buffer, bytes_to_read, bytes_read, overlapped);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_win32_submission(
        observer,
        YDDR_WINAPI_API_READ_FILE,
        begin,
        end,
        handle,
        overlapped,
        result,
        last_error,
        wsa_error,
        bytes_to_read,
        safe_read_dword(bytes_read),
        0,
        DeviceCommand{},
        0);
    return result;
}

BOOL WINAPI hook_write_file(
    HANDLE handle,
    LPCVOID buffer,
    DWORD bytes_to_write,
    LPDWORD bytes_written,
    LPOVERLAPPED overlapped) noexcept {
    Observer& observer = Observer::instance();
    WriteFileFn real = observer.real().write_file;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, buffer, bytes_to_write, bytes_written, overlapped);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle, buffer, bytes_to_write, bytes_written, overlapped);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_win32_submission(
        observer,
        YDDR_WINAPI_API_WRITE_FILE,
        begin,
        end,
        handle,
        overlapped,
        result,
        last_error,
        wsa_error,
        bytes_to_write,
        safe_read_dword(bytes_written),
        0,
        DeviceCommand{},
        0);
    return result;
}

BOOL WINAPI hook_get_overlapped_result(
    HANDLE handle,
    LPOVERLAPPED overlapped,
    LPDWORD transferred,
    BOOL wait) noexcept {
    Observer& observer = Observer::instance();
    GetOverlappedResultFn real = observer.real().get_overlapped_result;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, overlapped, transferred, wait);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle, overlapped, transferred, wait);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool incomplete = result == FALSE && last_error == ERROR_IO_INCOMPLETE;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_GET_OVERLAPPED_RESULT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.completed_bytes = safe_read_dword(transferred);
    event.auxiliary = wait;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (incomplete) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
    } else {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_COMPLETION;
        attach_completion(
            observer,
            &event,
            reinterpret_cast<uintptr_t>(overlapped),
            end);
    }
    finish_file_event(
        observer,
        &event,
        last_error,
        wsa_error,
        result == FALSE && !incomplete &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0);
    return result;
}

BOOL WINAPI hook_get_queued_completion_status(
    HANDLE completion_port,
    LPDWORD transferred,
    PULONG_PTR completion_key,
    LPOVERLAPPED* overlapped,
    DWORD milliseconds) noexcept {
    Observer& observer = Observer::instance();
    GetQueuedCompletionStatusFn real = observer.real().get_queued_completion_status;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(completion_port, transferred, completion_key, overlapped, milliseconds);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(completion_port, transferred, completion_key, overlapped, milliseconds);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    LPOVERLAPPED completed = safe_read_overlapped(overlapped);
    const bool completion = completed != nullptr;
    const bool failed = result == FALSE && completion;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(completion_port);
    event.overlapped = reinterpret_cast<uint64_t>(completed);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.completed_bytes = safe_read_dword(transferred);
    event.auxiliary = completion ? safe_read_ulong_ptr(completion_key) : milliseconds;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (completion) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_COMPLETION;
        attach_completion(
            observer,
            &event,
            reinterpret_cast<uintptr_t>(completed),
            end);
    }
    finish_file_event(
        observer,
        &event,
        last_error,
        wsa_error,
        failed && (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0);
    return result;
}

BOOL WINAPI hook_get_queued_completion_status_ex(
    HANDLE completion_port,
    LPOVERLAPPED_ENTRY entries,
    ULONG count,
    PULONG removed,
    DWORD milliseconds,
    BOOL alertable) noexcept {
    Observer& observer = Observer::instance();
    GetQueuedCompletionStatusExFn real = observer.real().get_queued_completion_status_ex;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(completion_port, entries, count, removed, milliseconds, alertable);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(completion_port, entries, count, removed, milliseconds, alertable);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const ULONG completed_count = result != FALSE
        ? std::min<ULONG>(safe_read_ulong(removed), std::min<ULONG>(count, 1024))
        : 0;
    if (completed_count == 0) {
        YddrWinApiEvent event = observer.make_event(
            YDDR_WINAPI_EVENT_API_RETURN,
            YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX,
            begin,
            end);
        event.object = reinterpret_cast<uint64_t>(completion_port);
        event.return_value = result;
        event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
        event.auxiliary = milliseconds;
        if (result == FALSE && last_error != WAIT_TIMEOUT) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
        }
        finish_file_event(
            observer,
            &event,
            last_error,
            wsa_error,
            result == FALSE && last_error != WAIT_TIMEOUT);
        return result;
    }
    __try {
        for (ULONG index = 0; index < completed_count; ++index) {
            const OVERLAPPED_ENTRY& entry = entries[index];
            YddrWinApiEvent event = observer.make_event(
                YDDR_WINAPI_EVENT_API_RETURN,
                YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX,
                begin,
                end);
            event.flags = YDDR_WINAPI_EVENT_FLAG_COMPLETION;
            if (completed_count > 1) {
                event.flags |= YDDR_WINAPI_EVENT_FLAG_MULTI_COMPLETION;
            }
            event.object = reinterpret_cast<uint64_t>(completion_port);
            event.overlapped = reinterpret_cast<uint64_t>(entry.lpOverlapped);
            event.return_value = result;
            event.completed_bytes = entry.dwNumberOfBytesTransferred;
            event.auxiliary = entry.lpCompletionKey;
            const NTSTATUS status = static_cast<NTSTATUS>(entry.Internal);
            if (status < 0) {
                event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED |
                    YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
                event.raw_error = status;
            }
            attach_completion(
                observer,
                &event,
                reinterpret_cast<uintptr_t>(entry.lpOverlapped),
                end);
            event.last_error = last_error;
            event.wsa_error = wsa_error;
            observer.submit(
                event,
                status < 0 && (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        YddrWinApiEvent event = observer.make_event(
            YDDR_WINAPI_EVENT_API_RETURN,
            YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX,
            begin,
            end);
        event.flags = YDDR_WINAPI_EVENT_FLAG_FAILED;
        event.object = reinterpret_cast<uint64_t>(completion_port);
        event.return_value = result;
        event.raw_error = ERROR_INVALID_ACCESS;
        event.last_error = last_error;
        event.wsa_error = wsa_error;
        observer.submit(event, true);
    }
    observer.leave_hook(last_error, wsa_error);
    return result;
}

HANDLE WINAPI hook_create_io_completion_port(
    HANDLE file,
    HANDLE existing_port,
    ULONG_PTR completion_key,
    DWORD concurrent_threads) noexcept {
    Observer& observer = Observer::instance();
    CreateIoCompletionPortFn real = observer.real().create_io_completion_port;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return nullptr;
    }
    if (!observer.try_enter_hook()) {
        return real(file, existing_port, completion_key, concurrent_threads);
    }
    const uint64_t begin = observer.qpc_now();
    HANDLE result = real(file, existing_port, completion_key, concurrent_threads);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CREATE_IO_COMPLETION_PORT,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(file);
    event.overlapped = reinterpret_cast<uint64_t>(existing_port);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = result == nullptr ? static_cast<int32_t>(last_error) : 0;
    event.auxiliary = completion_key;
    event.control_code = concurrent_threads;
    if (result == nullptr) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, result == nullptr);
    return result;
}

BOOL WINAPI hook_post_queued_completion_status(
    HANDLE completion_port,
    DWORD transferred,
    ULONG_PTR completion_key,
    LPOVERLAPPED overlapped) noexcept {
    Observer& observer = Observer::instance();
    PostQueuedCompletionStatusFn real = observer.real().post_queued_completion_status;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(completion_port, transferred, completion_key, overlapped);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(completion_port, transferred, completion_key, overlapped);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_POST_QUEUED_COMPLETION_STATUS,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(completion_port);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    event.completed_bytes = transferred;
    event.auxiliary = completion_key;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

BOOL WINAPI hook_device_io_control(
    HANDLE handle,
    DWORD control_code,
    LPVOID input,
    DWORD input_bytes,
    LPVOID output,
    DWORD output_bytes,
    LPDWORD bytes_returned,
    LPOVERLAPPED overlapped) noexcept {
    Observer& observer = Observer::instance();
    DeviceIoControlFn real = observer.real().device_io_control;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(
            handle,
            control_code,
            input,
            input_bytes,
            output,
            output_bytes,
            bytes_returned,
            overlapped);
    }
    const DeviceCommand device_command =
        safe_read_yumedisk_command(control_code, input, input_bytes);
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(
        handle,
        control_code,
        input,
        input_bytes,
        output,
        output_bytes,
        bytes_returned,
        overlapped);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_win32_submission(
        observer,
        YDDR_WINAPI_API_DEVICE_IO_CONTROL,
        begin,
        end,
        handle,
        overlapped,
        result,
        last_error,
        wsa_error,
        input_bytes,
        safe_read_dword(bytes_returned),
        control_code,
        device_command,
        output_bytes);
    return result;
}

BOOL WINAPI hook_cancel_io(HANDLE handle) noexcept {
    Observer& observer = Observer::instance();
    CancelIoFn real = observer.real().cancel_io;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle);
    }
    PendingOperation operation{};
    const uint32_t linked_operations = observer.pending().mark_cancellation_by_object(
        observer.generation(),
        reinterpret_cast<uintptr_t>(handle),
        GetCurrentThreadId(),
        &operation);
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CANCEL_IO,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (linked_operations != 0) {
        event.related_api = operation.api;
        event.correlation_id = operation.correlation_id;
        event.submitted_qpc = operation.submitted_qpc;
        event.control_code = operation.control_code;
        event.completed_bytes = linked_operations;
        if (result != FALSE) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
        }
    }
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

BOOL WINAPI hook_cancel_io_ex(HANDLE handle, LPOVERLAPPED overlapped) noexcept {
    Observer& observer = Observer::instance();
    CancelIoExFn real = observer.real().cancel_io_ex;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, overlapped);
    }
    PendingOperation operation{};
    const uint32_t linked_operations = overlapped != nullptr
        ? observer.pending().mark_cancellation_by_key(
              observer.generation(),
              reinterpret_cast<uintptr_t>(overlapped),
              &operation)
        : observer.pending().mark_cancellation_by_object(
              observer.generation(),
              reinterpret_cast<uintptr_t>(handle),
              0,
              &operation);
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(handle, overlapped);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CANCEL_IO_EX,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (linked_operations != 0) {
        event.related_api = operation.api;
        event.correlation_id = operation.correlation_id;
        event.submitted_qpc = operation.submitted_qpc;
        event.control_code = operation.control_code;
        event.completed_bytes = linked_operations;
        if (result != FALSE) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
        }
    }
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

HANDLE WINAPI hook_create_file_w(
    LPCWSTR path,
    DWORD access,
    DWORD share,
    LPSECURITY_ATTRIBUTES security,
    DWORD disposition,
    DWORD attributes,
    HANDLE template_file) noexcept {
    Observer& observer = Observer::instance();
    CreateFileWFn real = observer.real().create_file_w;
    if (real == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (!observer.try_enter_hook()) {
        return real(path, access, share, security, disposition, attributes, template_file);
    }
    const uint64_t begin = observer.qpc_now();
    HANDLE result = real(path, access, share, security, disposition, attributes, template_file);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == INVALID_HANDLE_VALUE;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CREATE_FILE_W,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(result);
    event.return_value = reinterpret_cast<int64_t>(result);
    event.raw_error = failed ? static_cast<int32_t>(last_error) : 0;
    event.requested_bytes = access;
    event.completed_bytes = share;
    event.control_code = disposition;
    event.auxiliary = attributes;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, failed);
    return result;
}

BOOL WINAPI hook_close_handle(HANDLE handle) noexcept {
    Observer& observer = Observer::instance();
    CloseHandleFn real = observer.real().close_handle;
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
    if (result != FALSE) {
        observer.pending().clear_object(observer.generation(), reinterpret_cast<uintptr_t>(handle));
    }
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CLOSE_HANDLE,
        begin,
        end);
    event.object = reinterpret_cast<uint64_t>(handle);
    event.return_value = result;
    event.raw_error = result == FALSE ? static_cast<int32_t>(last_error) : 0;
    if (result == FALSE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_file_event(observer, &event, last_error, wsa_error, result == FALSE);
    return result;
}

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
        return real(handle, event, apc_routine, apc_context, io_status_block, buffer, length, byte_offset, key);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        handle, event, apc_routine, apc_context, io_status_block, buffer, length, byte_offset, key);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_native_submission(
        observer, YDDR_WINAPI_API_NT_READ_FILE, begin, end, handle, event, apc_context,
        event == nullptr && apc_routine == nullptr && apc_context == nullptr, io_status_block,
        length, 0, DeviceCommand{}, read_offset(byte_offset), status, last_error, wsa_error);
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
        return real(handle, event, apc_routine, apc_context, io_status_block, buffer, length, byte_offset, key);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        handle, event, apc_routine, apc_context, io_status_block, buffer, length, byte_offset, key);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_native_submission(
        observer, YDDR_WINAPI_API_NT_WRITE_FILE, begin, end, handle, event, apc_context, false,
        io_status_block,
        length, 0, DeviceCommand{}, read_offset(byte_offset), status, last_error, wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_device_io_control_file(
    HANDLE handle,
    HANDLE event,
    PIO_APC_ROUTINE apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    ULONG control_code,
    PVOID input,
    ULONG input_bytes,
    PVOID output,
    ULONG output_bytes) noexcept {
    Observer& observer = Observer::instance();
    NtDeviceIoControlFileFn real = observer.real().nt_device_io_control_file;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(
            handle, event, apc_routine, apc_context, io_status_block, control_code,
            input, input_bytes, output, output_bytes);
    }
    const DeviceCommand device_command =
        safe_read_yumedisk_command(control_code, input, input_bytes);
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        handle, event, apc_routine, apc_context, io_status_block, control_code,
        input, input_bytes, output, output_bytes);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    observe_native_submission(
        observer, YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE, begin, end, handle, event,
        apc_context, false, io_status_block, input_bytes, control_code, device_command, output_bytes,
        status, last_error, wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_cancel_io_file_ex(
    HANDLE handle,
    PIO_STATUS_BLOCK request_to_cancel,
    PIO_STATUS_BLOCK io_status_block) noexcept {
    Observer& observer = Observer::instance();
    NtCancelIoFileExFn real = observer.real().nt_cancel_io_file_ex;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(handle, request_to_cancel, io_status_block);
    }
    PendingOperation operation{};
    const uint32_t linked_operations = request_to_cancel != nullptr
        ? observer.pending().mark_cancellation_by_key(
              observer.generation(),
              reinterpret_cast<uintptr_t>(request_to_cancel),
              &operation)
        : observer.pending().mark_cancellation_by_object(
              observer.generation(),
              reinterpret_cast<uintptr_t>(handle),
              0,
              &operation);
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(handle, request_to_cancel, io_status_block);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_NT_CANCEL_IO_FILE_EX,
        begin,
        end);
    event.flags = YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    event.object = reinterpret_cast<uint64_t>(handle);
    event.overlapped = reinterpret_cast<uint64_t>(request_to_cancel);
    event.return_value = status;
    event.raw_error = status;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    if (linked_operations != 0) {
        event.related_api = operation.api;
        event.correlation_id = operation.correlation_id;
        event.submitted_qpc = operation.submitted_qpc;
        event.control_code = operation.control_code;
        event.completed_bytes = linked_operations;
        apply_device_command(
            &event,
            DeviceCommand{operation.device_command, operation.has_device_command});
        event.auxiliary = end >= operation.submitted_qpc
            ? end - operation.submitted_qpc
            : 0;
        if (status == kStatusSuccess || status == kStatusNotFound) {
            event.flags |= YDDR_WINAPI_EVENT_FLAG_EXPECTED;
        }
    }
    if (status < 0) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    observer.submit(
        event,
        status < 0 && (event.flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) == 0);
    observer.leave_hook(last_error, wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_create_file(
    PHANDLE output_handle,
    ACCESS_MASK access,
    POBJECT_ATTRIBUTES attributes,
    PIO_STATUS_BLOCK io_status_block,
    PLARGE_INTEGER allocation_size,
    ULONG file_attributes,
    ULONG share_access,
    ULONG create_disposition,
    ULONG create_options,
    PVOID extended_attributes,
    ULONG extended_attributes_bytes) noexcept {
    Observer& observer = Observer::instance();
    NtCreateFileFn real = observer.real().nt_create_file;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(output_handle, access, attributes, io_status_block, allocation_size,
            file_attributes, share_access, create_disposition, create_options,
            extended_attributes, extended_attributes_bytes);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(output_handle, access, attributes, io_status_block, allocation_size,
        file_attributes, share_access, create_disposition, create_options,
        extended_attributes, extended_attributes_bytes);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_NT_CREATE_FILE,
        begin,
        end);
    event.flags = YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    event.object = reinterpret_cast<uint64_t>(safe_read_handle(output_handle));
    event.return_value = status;
    event.raw_error = status;
    event.requested_bytes = access;
    event.completed_bytes = share_access;
    event.control_code = create_disposition;
    event.auxiliary = create_options;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    if (status < 0) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    observer.submit(event, status < 0);
    observer.leave_hook(last_error, wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_open_file(
    PHANDLE output_handle,
    ACCESS_MASK access,
    POBJECT_ATTRIBUTES attributes,
    PIO_STATUS_BLOCK io_status_block,
    ULONG share_access,
    ULONG open_options) noexcept {
    Observer& observer = Observer::instance();
    NtOpenFileFn real = observer.real().nt_open_file;
    if (real == nullptr) {
        return kStatusNotImplemented;
    }
    if (!observer.try_enter_hook()) {
        return real(output_handle, access, attributes, io_status_block, share_access, open_options);
    }
    const uint64_t begin = observer.qpc_now();
    const NTSTATUS status = real(
        output_handle, access, attributes, io_status_block, share_access, open_options);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_NT_OPEN_FILE,
        begin,
        end);
    event.flags = YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    event.object = reinterpret_cast<uint64_t>(safe_read_handle(output_handle));
    event.return_value = status;
    event.raw_error = status;
    event.requested_bytes = access;
    event.completed_bytes = share_access;
    event.auxiliary = open_options;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    if (status < 0) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    observer.submit(event, status < 0);
    observer.leave_hook(last_error, wsa_error);
    return status;
}

void register_file_device_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_FILE_HOOK(module, name, api, field, hook) \
    (void)catalog.add({ \
        module, name, api, YDDR_WINAPI_DOMAIN_FILE_DEVICE, \
        function_address(real.field), function_address(&hook)})
    YDDR_FILE_HOOK(SystemModule::Kernel, "ReadFile", YDDR_WINAPI_API_READ_FILE, read_file, hook_read_file);
    YDDR_FILE_HOOK(SystemModule::Kernel, "WriteFile", YDDR_WINAPI_API_WRITE_FILE, write_file, hook_write_file);
    YDDR_FILE_HOOK(SystemModule::Kernel, "GetOverlappedResult", YDDR_WINAPI_API_GET_OVERLAPPED_RESULT, get_overlapped_result, hook_get_overlapped_result);
    YDDR_FILE_HOOK(SystemModule::Kernel, "GetQueuedCompletionStatus", YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS, get_queued_completion_status, hook_get_queued_completion_status);
    YDDR_FILE_HOOK(SystemModule::Kernel, "GetQueuedCompletionStatusEx", YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX, get_queued_completion_status_ex, hook_get_queued_completion_status_ex);
    YDDR_FILE_HOOK(SystemModule::Kernel, "CreateIoCompletionPort", YDDR_WINAPI_API_CREATE_IO_COMPLETION_PORT, create_io_completion_port, hook_create_io_completion_port);
    YDDR_FILE_HOOK(SystemModule::Kernel, "PostQueuedCompletionStatus", YDDR_WINAPI_API_POST_QUEUED_COMPLETION_STATUS, post_queued_completion_status, hook_post_queued_completion_status);
    YDDR_FILE_HOOK(SystemModule::Kernel, "DeviceIoControl", YDDR_WINAPI_API_DEVICE_IO_CONTROL, device_io_control, hook_device_io_control);
    YDDR_FILE_HOOK(SystemModule::Kernel, "CancelIo", YDDR_WINAPI_API_CANCEL_IO, cancel_io, hook_cancel_io);
    YDDR_FILE_HOOK(SystemModule::Kernel, "CancelIoEx", YDDR_WINAPI_API_CANCEL_IO_EX, cancel_io_ex, hook_cancel_io_ex);
    YDDR_FILE_HOOK(SystemModule::Kernel, "CreateFileW", YDDR_WINAPI_API_CREATE_FILE_W, create_file_w, hook_create_file_w);
    YDDR_FILE_HOOK(SystemModule::Kernel, "CloseHandle", YDDR_WINAPI_API_CLOSE_HANDLE, close_handle, hook_close_handle);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtReadFile", YDDR_WINAPI_API_NT_READ_FILE, nt_read_file, hook_nt_read_file);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtWriteFile", YDDR_WINAPI_API_NT_WRITE_FILE, nt_write_file, hook_nt_write_file);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtDeviceIoControlFile", YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE, nt_device_io_control_file, hook_nt_device_io_control_file);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtCancelIoFileEx", YDDR_WINAPI_API_NT_CANCEL_IO_FILE_EX, nt_cancel_io_file_ex, hook_nt_cancel_io_file_ex);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtCreateFile", YDDR_WINAPI_API_NT_CREATE_FILE, nt_create_file, hook_nt_create_file);
    YDDR_FILE_HOOK(SystemModule::Ntdll, "NtOpenFile", YDDR_WINAPI_API_NT_OPEN_FILE, nt_open_file, hook_nt_open_file);
#undef YDDR_FILE_HOOK
}

} // namespace yddr::winapi
