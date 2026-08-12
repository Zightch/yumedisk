#include "domain/error.h"

#include "hook/catalog.h"
#include "runtime/observer.h"

namespace yddr::winapi {
namespace {

constexpr NTSTATUS kStatusPending = static_cast<NTSTATUS>(0x00000103L);

} // namespace

DWORD WINAPI hook_get_last_error() noexcept {
    Observer& observer = Observer::instance();
    GetLastErrorFn real = observer.real().get_last_error;
    if (real == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }
    const DWORD value = real();
    if (!observer.try_enter_hook()) {
        observer.restore_errors(value, static_cast<int>(value));
        return value;
    }
    const uint64_t begin = observer.qpc_now();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_GET_LAST_ERROR,
        begin,
        end);
    event.return_value = value;
    event.raw_error = static_cast<int32_t>(value);
    event.last_error = value;
    event.wsa_error = static_cast<int32_t>(value);
    if (value == WSAEWOULDBLOCK) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    if (value == ERROR_IO_PENDING || value == ERROR_IO_INCOMPLETE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
    }
    const bool expected_async = value == ERROR_SUCCESS || value == WSAEWOULDBLOCK ||
        value == ERROR_IO_PENDING || value == ERROR_IO_INCOMPLETE;
    observer.submit(event, !expected_async);
    observer.leave_hook(value, static_cast<int>(value));
    return value;
}

int WSAAPI hook_wsa_get_last_error() noexcept {
    Observer& observer = Observer::instance();
    WsaGetLastErrorFn real = observer.real().wsa_get_last_error;
    if (real == nullptr) {
        return WSAEOPNOTSUPP;
    }
    const int value = real();
    const DWORD last_error = observer.real().get_last_error();
    if (!observer.try_enter_hook()) {
        observer.restore_errors(last_error, value);
        return value;
    }
    const uint64_t begin = observer.qpc_now();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_WSA_GET_LAST_ERROR,
        begin,
        end);
    event.return_value = value;
    event.raw_error = value;
    event.last_error = last_error;
    event.wsa_error = value;
    if (value == WSAEWOULDBLOCK) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_NONBLOCKING;
    }
    if (value == WSA_IO_PENDING || value == WSA_IO_INCOMPLETE) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
    }
    const bool expected_async = value == ERROR_SUCCESS || value == WSAEWOULDBLOCK ||
        value == WSA_IO_PENDING || value == WSA_IO_INCOMPLETE;
    observer.submit(event, !expected_async);
    observer.leave_hook(last_error, value);
    return value;
}

ULONG NTAPI hook_rtl_nt_status_to_dos_error(NTSTATUS status) noexcept {
    Observer& observer = Observer::instance();
    RtlNtStatusToDosErrorFn real = observer.real().rtl_nt_status_to_dos_error;
    if (real == nullptr) {
        return ERROR_MR_MID_NOT_FOUND;
    }
    if (!observer.try_enter_hook()) {
        return real(status);
    }
    const uint64_t begin = observer.qpc_now();
    const ULONG result = real(status);
    const DWORD last_error = observer.real().get_last_error();
    const int wsa_error = observer.real().wsa_get_last_error();
    const uint64_t end = observer.qpc_now();
    YddrWinApiEvent event = observer.make_event(
        YDDR_WINAPI_EVENT_API_RETURN,
        YDDR_WINAPI_API_RTL_NT_STATUS_TO_DOS_ERROR,
        begin,
        end);
    event.flags = YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS;
    event.return_value = result;
    event.raw_error = static_cast<int32_t>(result);
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    event.auxiliary = static_cast<uint32_t>(status);
    if (status == kStatusPending || result == ERROR_IO_PENDING) {
        event.flags |= YDDR_WINAPI_EVENT_FLAG_PENDING;
    }
    observer.submit(event, result == ERROR_IO_PENDING && status != kStatusPending);
    observer.leave_hook(last_error, wsa_error);
    return result;
}

void register_error_hooks(HookCatalog& catalog, RealApis& real) noexcept {
    (void)catalog.add({
        SystemModule::Kernel,
        "GetLastError",
        YDDR_WINAPI_API_GET_LAST_ERROR,
        YDDR_WINAPI_DOMAIN_ERROR,
        function_address(real.get_last_error),
        function_address(&hook_get_last_error)});
    (void)catalog.add({
        SystemModule::Winsock,
        "WSAGetLastError",
        YDDR_WINAPI_API_WSA_GET_LAST_ERROR,
        YDDR_WINAPI_DOMAIN_ERROR,
        function_address(real.wsa_get_last_error),
        function_address(&hook_wsa_get_last_error)});
    (void)catalog.add({
        SystemModule::Ntdll,
        "RtlNtStatusToDosError",
        YDDR_WINAPI_API_RTL_NT_STATUS_TO_DOS_ERROR,
        YDDR_WINAPI_DOMAIN_ERROR,
        function_address(real.rtl_nt_status_to_dos_error),
        function_address(&hook_rtl_nt_status_to_dos_error)});
}

} // namespace yddr::winapi
