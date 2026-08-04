#include "domain/winsock.h"

#include "runtime/observer.h"

#include <algorithm>
#include <cstdint>
#include <limits>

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

uint32_t requested_from_buffers(const WSABUF* buffers, DWORD count) noexcept {
    if (buffers == nullptr) {
        return 0;
    }
    uint64_t total = 0;
    __try {
        const DWORD bounded = std::min<DWORD>(count, 64);
        for (DWORD index = 0; index < bounded; ++index) {
            total += buffers[index].len;
            if (total >= std::numeric_limits<uint32_t>::max()) {
                return std::numeric_limits<uint32_t>::max();
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return static_cast<uint32_t>(total);
}

void finish_socket_event(
    Observer& observer,
    YddrWinApiEvent* event,
    DWORD last_error,
    int wsa_error,
    bool capture_stack) noexcept {
    event->last_error = last_error;
    event->wsa_error = wsa_error;
    observer.submit(*event, capture_stack);
    observer.leave_hook(last_error, wsa_error);
}

} // namespace

int WSAAPI hook_recv(SOCKET socket, char* buffer, int length, int flags) noexcept {
    Observer& observer = Observer::instance();
    RecvFn real = observer.real().recv;
    if (real == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, buffer, length, flags);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, buffer, length, flags);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == SOCKET_ERROR;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_RECV,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = length > 0 ? static_cast<uint32_t>(length) : 0;
    event.completed_bytes = result > 0 ? static_cast<uint32_t>(result) : 0;
    event.auxiliary = static_cast<uint32_t>(flags);
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed);
    return result;
}

int WSAAPI hook_send(SOCKET socket, const char* buffer, int length, int flags) noexcept {
    Observer& observer = Observer::instance();
    SendFn real = observer.real().send;
    if (real == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, buffer, length, flags);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, buffer, length, flags);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == SOCKET_ERROR;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SEND,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = length > 0 ? static_cast<uint32_t>(length) : 0;
    event.completed_bytes = result > 0 ? static_cast<uint32_t>(result) : 0;
    event.auxiliary = static_cast<uint32_t>(flags);
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed);
    return result;
}

int WSAAPI hook_wsa_recv(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD received,
    LPDWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept {
    Observer& observer = Observer::instance();
    WsaRecvFn real = observer.real().wsa_recv;
    if (real == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, buffers, buffer_count, received, flags, overlapped, completion_routine);
    }
    const uint64_t begin = observer.qpc_now();
    const int result =
        real(socket, buffers, buffer_count, received, flags, overlapped, completion_routine);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const uint32_t requested = requested_from_buffers(buffers, buffer_count);
    const bool failed = result == SOCKET_ERROR;
    const bool pending = failed && wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WSA_RECV,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = requested;
    event.completed_bytes = safe_read_dword(received);
    event.auxiliary = safe_read_dword(flags);
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (pending) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
        PendingOperation operation{};
        operation.generation = observer.generation();
        operation.key = reinterpret_cast<uintptr_t>(overlapped);
        operation.object = static_cast<uintptr_t>(socket);
        operation.wait_object = static_cast<uintptr_t>(socket);
        operation.api = YDDR_WINAPI_API_WSA_RECV;
        operation.submitted_qpc = begin;
        operation.requested_bytes = requested;
        operation.thread_id = GetCurrentThreadId();
        event.correlation_id = observer.pending().add(operation);
        event.submitted_qpc = begin;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed && !pending);
    return result;
}

int WSAAPI hook_wsa_send(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD sent,
    DWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept {
    Observer& observer = Observer::instance();
    WsaSendFn real = observer.real().wsa_send;
    if (real == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, buffers, buffer_count, sent, flags, overlapped, completion_routine);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, buffers, buffer_count, sent, flags, overlapped, completion_routine);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const uint32_t requested = requested_from_buffers(buffers, buffer_count);
    const bool failed = result == SOCKET_ERROR;
    const bool pending = failed && wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WSA_SEND,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = requested;
    event.completed_bytes = safe_read_dword(sent);
    event.auxiliary = flags;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (pending) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
        PendingOperation operation{};
        operation.generation = observer.generation();
        operation.key = reinterpret_cast<uintptr_t>(overlapped);
        operation.object = static_cast<uintptr_t>(socket);
        operation.wait_object = static_cast<uintptr_t>(socket);
        operation.api = YDDR_WINAPI_API_WSA_SEND;
        operation.submitted_qpc = begin;
        operation.requested_bytes = requested;
        operation.thread_id = GetCurrentThreadId();
        event.correlation_id = observer.pending().add(operation);
        event.submitted_qpc = begin;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed && !pending);
    return result;
}

BOOL WSAAPI hook_wsa_get_overlapped_result(
    SOCKET socket,
    LPWSAOVERLAPPED overlapped,
    LPDWORD transferred,
    BOOL wait,
    LPDWORD flags) noexcept {
    Observer& observer = Observer::instance();
    WsaGetOverlappedResultFn real = observer.real().wsa_get_overlapped_result;
    if (real == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return FALSE;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, overlapped, transferred, wait, flags);
    }
    const uint64_t begin = observer.qpc_now();
    const BOOL result = real(socket, overlapped, transferred, wait, flags);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == FALSE;
    const bool still_pending = failed &&
        (wsa_error == WSA_IO_INCOMPLETE || wsa_error == WSA_IO_PENDING);
    PendingOperation operation{};
    const bool found = !still_pending && observer.pending().take(
        observer.generation(),
        reinterpret_cast<uintptr_t>(overlapped),
        &operation);
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WSA_GET_OVERLAPPED_RESULT,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.completed_bytes = safe_read_dword(transferred);
    event.auxiliary = safe_read_dword(flags);
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (still_pending) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
    } else {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_COMPLETION;
    }
    if (found) {
        event.related_api = operation.api;
        event.correlation_id = operation.correlation_id;
        event.submitted_qpc = operation.submitted_qpc;
        event.requested_bytes = operation.requested_bytes;
        event.auxiliary = end >= operation.submitted_qpc
            ? end - operation.submitted_qpc
            : 0;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed && !still_pending);
    return result;
}

} // namespace yddr::winapi
