#include "runtime/real_apis.h"

namespace yddr::winapi {
namespace {

template <typename Function>
Function resolve_api(const wchar_t* module_name, const char* function_name) noexcept {
    HMODULE module = GetModuleHandleW(module_name);
    if (module == nullptr) {
        module = LoadLibraryW(module_name);
    }
    if (module == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Function>(GetProcAddress(module, function_name));
}

} // namespace

bool RealApis::resolve() noexcept {
    recv = resolve_api<RecvFn>(L"ws2_32.dll", "recv");
    send = resolve_api<SendFn>(L"ws2_32.dll", "send");
    wsa_recv = resolve_api<WsaRecvFn>(L"ws2_32.dll", "WSARecv");
    wsa_send = resolve_api<WsaSendFn>(L"ws2_32.dll", "WSASend");
    wsa_get_overlapped_result = resolve_api<WsaGetOverlappedResultFn>(
        L"ws2_32.dll",
        "WSAGetOverlappedResult");
    wsa_get_last_error = resolve_api<WsaGetLastErrorFn>(L"ws2_32.dll", "WSAGetLastError");
    wsa_set_last_error = resolve_api<WsaSetLastErrorFn>(L"ws2_32.dll", "WSASetLastError");
    get_last_error = resolve_api<GetLastErrorFn>(L"kernel32.dll", "GetLastError");
    set_last_error = resolve_api<SetLastErrorFn>(L"kernel32.dll", "SetLastError");
    wait_for_single_object = resolve_api<WaitForSingleObjectFn>(
        L"kernel32.dll",
        "WaitForSingleObject");
    capture_stack = resolve_api<CaptureStackFn>(L"ntdll.dll", "RtlCaptureStackBackTrace");
    nt_read_file = resolve_api<NtReadFileFn>(L"ntdll.dll", "NtReadFile");
    nt_write_file = resolve_api<NtWriteFileFn>(L"ntdll.dll", "NtWriteFile");
    rtl_nt_status_to_dos_error = resolve_api<RtlNtStatusToDosErrorFn>(
        L"ntdll.dll",
        "RtlNtStatusToDosError");

    return recv != nullptr && send != nullptr && wsa_recv != nullptr && wsa_send != nullptr &&
        wsa_get_overlapped_result != nullptr && wsa_get_last_error != nullptr &&
        wsa_set_last_error != nullptr && get_last_error != nullptr && set_last_error != nullptr &&
        wait_for_single_object != nullptr && capture_stack != nullptr &&
        nt_read_file != nullptr && nt_write_file != nullptr &&
        rtl_nt_status_to_dos_error != nullptr;
}

} // namespace yddr::winapi
