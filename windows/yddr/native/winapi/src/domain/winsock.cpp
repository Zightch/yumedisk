#include "domain/winsock.h"

#include "hook/catalog.h"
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

uint32_t safe_read_ulong(const u_long* value) noexcept {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return static_cast<uint32_t>(*value);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint64_t timeout_microseconds(const timeval* timeout) noexcept {
    if (timeout == nullptr) {
        return UINT64_MAX;
    }
    __try {
        const uint64_t seconds = timeout->tv_sec > 0
            ? static_cast<uint64_t>(timeout->tv_sec)
            : 0;
        const uint64_t microseconds = timeout->tv_usec > 0
            ? static_cast<uint64_t>(timeout->tv_usec)
            : 0;
        return seconds > (UINT64_MAX - microseconds) / 1'000'000
            ? UINT64_MAX
            : seconds * 1'000'000 + microseconds;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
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
    if (failed && wsa_error == WSAEWOULDBLOCK) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    finish_socket_event(
        observer,
        &event,
        last_error,
        wsa_error,
        failed && wsa_error != WSAEWOULDBLOCK);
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
    if (failed && wsa_error == WSAEWOULDBLOCK) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    finish_socket_event(
        observer,
        &event,
        last_error,
        wsa_error,
        failed && wsa_error != WSAEWOULDBLOCK);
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

int WSAAPI hook_connect(SOCKET socket, const sockaddr* address, int address_length) noexcept {
    Observer& observer = Observer::instance();
    ConnectFn real = observer.real().connect;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, address, address_length);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, address, address_length);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == SOCKET_ERROR;
    const bool nonblocking = failed &&
        (wsa_error == WSAEWOULDBLOCK || wsa_error == WSAEINPROGRESS ||
         wsa_error == WSAEALREADY);
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CONNECT,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = address_length > 0 ? static_cast<uint32_t>(address_length) : 0;
    if (failed) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    if (nonblocking) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed && !nonblocking);
    return result;
}

int WSAAPI hook_socket_shutdown(SOCKET socket, int how) noexcept {
    Observer& observer = Observer::instance();
    SocketShutdownFn real = observer.real().socket_shutdown;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket, how);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, how);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SHUTDOWN,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = result == SOCKET_ERROR ? wsa_error : 0;
    event.auxiliary = static_cast<uint32_t>(how);
    if (result == SOCKET_ERROR) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, result == SOCKET_ERROR);
    return result;
}

int WSAAPI hook_close_socket(SOCKET socket) noexcept {
    Observer& observer = Observer::instance();
    CloseSocketFn real = observer.real().close_socket;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(socket);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_CLOSE_SOCKET,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = result == SOCKET_ERROR ? wsa_error : 0;
    if (result == SOCKET_ERROR) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, result == SOCKET_ERROR);
    return result;
}

int WSAAPI hook_wsa_ioctl(
    SOCKET socket,
    DWORD control_code,
    LPVOID input,
    DWORD input_bytes,
    LPVOID output,
    DWORD output_bytes,
    LPDWORD bytes_returned,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept {
    Observer& observer = Observer::instance();
    WsaIoctlFn real = observer.real().wsa_ioctl;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(
            socket,
            control_code,
            input,
            input_bytes,
            output,
            output_bytes,
            bytes_returned,
            overlapped,
            completion_routine);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(
        socket,
        control_code,
        input,
        input_bytes,
        output,
        output_bytes,
        bytes_returned,
        overlapped,
        completion_routine);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    const bool failed = result == SOCKET_ERROR;
    const bool pending = failed && wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WSA_IOCTL,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.overlapped = reinterpret_cast<uint64_t>(overlapped);
    event.return_value = result;
    event.raw_error = failed ? wsa_error : 0;
    event.requested_bytes = input_bytes;
    event.completed_bytes = safe_read_dword(bytes_returned);
    event.control_code = control_code;
    event.auxiliary = output_bytes;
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
        operation.api = YDDR_WINAPI_API_WSA_IOCTL;
        operation.submitted_qpc = begin;
        operation.requested_bytes = input_bytes;
        operation.thread_id = GetCurrentThreadId();
        event.correlation_id = observer.pending().add(operation);
        event.submitted_qpc = begin;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, failed && !pending);
    return result;
}

int WSAAPI hook_select(
    int ignored,
    fd_set* read_set,
    fd_set* write_set,
    fd_set* except_set,
    const timeval* timeout) noexcept {
    Observer& observer = Observer::instance();
    SelectFn real = observer.real().select;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    if (!observer.try_enter_hook()) {
        return real(ignored, read_set, write_set, except_set, timeout);
    }
    const uint64_t wait_microseconds = timeout_microseconds(timeout);
    const uint64_t begin = observer.qpc_now();
    const int result = real(ignored, read_set, write_set, except_set, timeout);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_SELECT,
        begin,
        end);
    event.return_value = result;
    event.raw_error = result == SOCKET_ERROR ? wsa_error : 0;
    event.auxiliary = wait_microseconds;
    if (result == SOCKET_ERROR) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, result == SOCKET_ERROR);
    return result;
}

int WSAAPI hook_ioctl_socket(SOCKET socket, long command, u_long* argument) noexcept {
    Observer& observer = Observer::instance();
    IoctlSocketFn real = observer.real().ioctl_socket;
    if (real == nullptr) {
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    const uint32_t input = safe_read_ulong(argument);
    if (!observer.try_enter_hook()) {
        return real(socket, command, argument);
    }
    const uint64_t begin = observer.qpc_now();
    const int result = real(socket, command, argument);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_IOCTLSOCKET,
        begin,
        end);
    event.object = static_cast<uint64_t>(socket);
    event.return_value = result;
    event.raw_error = result == SOCKET_ERROR ? wsa_error : 0;
    event.control_code = static_cast<uint32_t>(command);
    event.requested_bytes = input;
    event.completed_bytes = safe_read_ulong(argument);
    if (command == FIONBIO && result != SOCKET_ERROR) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    if (result == SOCKET_ERROR) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_FAILED;
    }
    finish_socket_event(observer, &event, last_error, wsa_error, result == SOCKET_ERROR);
    return result;
}

void register_network_hooks(HookCatalog& catalog, RealApis& real) noexcept {
#define YDDR_NETWORK_HOOK(name, api, field, hook) \
    (void)catalog.add({ \
        SystemModule::Winsock, \
        name, \
        api, \
        YDDR_WINAPI_DOMAIN_NETWORK, \
        function_address(real.field), \
        function_address(&hook)})
    YDDR_NETWORK_HOOK("recv", YDDR_WINAPI_API_RECV, recv, hook_recv);
    YDDR_NETWORK_HOOK("send", YDDR_WINAPI_API_SEND, send, hook_send);
    YDDR_NETWORK_HOOK("WSARecv", YDDR_WINAPI_API_WSA_RECV, wsa_recv, hook_wsa_recv);
    YDDR_NETWORK_HOOK("WSASend", YDDR_WINAPI_API_WSA_SEND, wsa_send, hook_wsa_send);
    YDDR_NETWORK_HOOK(
        "WSAGetOverlappedResult",
        YDDR_WINAPI_API_WSA_GET_OVERLAPPED_RESULT,
        wsa_get_overlapped_result,
        hook_wsa_get_overlapped_result);
    YDDR_NETWORK_HOOK("connect", YDDR_WINAPI_API_CONNECT, connect, hook_connect);
    YDDR_NETWORK_HOOK(
        "shutdown",
        YDDR_WINAPI_API_SHUTDOWN,
        socket_shutdown,
        hook_socket_shutdown);
    YDDR_NETWORK_HOOK(
        "closesocket",
        YDDR_WINAPI_API_CLOSE_SOCKET,
        close_socket,
        hook_close_socket);
    YDDR_NETWORK_HOOK("WSAIoctl", YDDR_WINAPI_API_WSA_IOCTL, wsa_ioctl, hook_wsa_ioctl);
    YDDR_NETWORK_HOOK("select", YDDR_WINAPI_API_SELECT, select, hook_select);
    YDDR_NETWORK_HOOK(
        "ioctlsocket",
        YDDR_WINAPI_API_IOCTLSOCKET,
        ioctl_socket,
        hook_ioctl_socket);
#undef YDDR_NETWORK_HOOK
}

} // namespace yddr::winapi
