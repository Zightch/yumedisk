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
    connect = resolve_api<ConnectFn>(L"ws2_32.dll", "connect");
    socket_shutdown = resolve_api<SocketShutdownFn>(L"ws2_32.dll", "shutdown");
    close_socket = resolve_api<CloseSocketFn>(L"ws2_32.dll", "closesocket");
    wsa_ioctl = resolve_api<WsaIoctlFn>(L"ws2_32.dll", "WSAIoctl");
    select = resolve_api<SelectFn>(L"ws2_32.dll", "select");
    ioctl_socket = resolve_api<IoctlSocketFn>(L"ws2_32.dll", "ioctlsocket");
    wsa_get_last_error = resolve_api<WsaGetLastErrorFn>(L"ws2_32.dll", "WSAGetLastError");
    wsa_set_last_error = resolve_api<WsaSetLastErrorFn>(L"ws2_32.dll", "WSASetLastError");

    get_last_error = resolve_api<GetLastErrorFn>(L"kernel32.dll", "GetLastError");
    set_last_error = resolve_api<SetLastErrorFn>(L"kernel32.dll", "SetLastError");
    read_file = resolve_api<ReadFileFn>(L"kernel32.dll", "ReadFile");
    write_file = resolve_api<WriteFileFn>(L"kernel32.dll", "WriteFile");
    get_overlapped_result = resolve_api<GetOverlappedResultFn>(
        L"kernel32.dll",
        "GetOverlappedResult");
    get_queued_completion_status = resolve_api<GetQueuedCompletionStatusFn>(
        L"kernel32.dll",
        "GetQueuedCompletionStatus");
    get_queued_completion_status_ex = resolve_api<GetQueuedCompletionStatusExFn>(
        L"kernel32.dll",
        "GetQueuedCompletionStatusEx");
    create_io_completion_port = resolve_api<CreateIoCompletionPortFn>(
        L"kernel32.dll",
        "CreateIoCompletionPort");
    post_queued_completion_status = resolve_api<PostQueuedCompletionStatusFn>(
        L"kernel32.dll",
        "PostQueuedCompletionStatus");
    device_io_control = resolve_api<DeviceIoControlFn>(L"kernel32.dll", "DeviceIoControl");
    cancel_io = resolve_api<CancelIoFn>(L"kernel32.dll", "CancelIo");
    cancel_io_ex = resolve_api<CancelIoExFn>(L"kernel32.dll", "CancelIoEx");
    create_file_w = resolve_api<CreateFileWFn>(L"kernel32.dll", "CreateFileW");
    close_handle = resolve_api<CloseHandleFn>(L"kernel32.dll", "CloseHandle");

    wait_for_single_object = resolve_api<WaitForSingleObjectFn>(
        L"kernel32.dll",
        "WaitForSingleObject");
    wait_for_single_object_ex = resolve_api<WaitForSingleObjectExFn>(
        L"kernel32.dll",
        "WaitForSingleObjectEx");
    wait_for_multiple_objects = resolve_api<WaitForMultipleObjectsFn>(
        L"kernel32.dll",
        "WaitForMultipleObjects");
    wait_for_multiple_objects_ex = resolve_api<WaitForMultipleObjectsExFn>(
        L"kernel32.dll",
        "WaitForMultipleObjectsEx");
    sleep = resolve_api<SleepFn>(L"kernel32.dll", "Sleep");
    sleep_ex = resolve_api<SleepExFn>(L"kernel32.dll", "SleepEx");
    set_event = resolve_api<SetEventFn>(L"kernel32.dll", "SetEvent");
    reset_event = resolve_api<ResetEventFn>(L"kernel32.dll", "ResetEvent");

    create_thread = resolve_api<CreateThreadFn>(L"kernel32.dll", "CreateThread");
    terminate_process = resolve_api<TerminateProcessFn>(L"kernel32.dll", "TerminateProcess");
    exit_process = resolve_api<ExitProcessFn>(L"kernel32.dll", "ExitProcess");

    load_library_ex_w = resolve_api<LoadLibraryExWFn>(L"kernel32.dll", "LoadLibraryExW");
    free_library = resolve_api<FreeLibraryFn>(L"kernel32.dll", "FreeLibrary");
    get_proc_address = resolve_api<GetProcAddressFn>(L"kernel32.dll", "GetProcAddress");
    ldr_get_procedure_address = resolve_api<LdrGetProcedureAddressFn>(
        L"ntdll.dll",
        "LdrGetProcedureAddress");
    add_vectored_exception_handler = resolve_api<AddVectoredExceptionHandlerFn>(
        L"kernel32.dll",
        "AddVectoredExceptionHandler");
    set_unhandled_exception_filter = resolve_api<SetUnhandledExceptionFilterFn>(
        L"kernel32.dll",
        "SetUnhandledExceptionFilter");

    virtual_alloc = resolve_api<VirtualAllocFn>(L"kernel32.dll", "VirtualAlloc");
    virtual_free = resolve_api<VirtualFreeFn>(L"kernel32.dll", "VirtualFree");
    virtual_protect = resolve_api<VirtualProtectFn>(L"kernel32.dll", "VirtualProtect");
    create_file_mapping_w = resolve_api<CreateFileMappingWFn>(
        L"kernel32.dll",
        "CreateFileMappingW");
    map_view_of_file = resolve_api<MapViewOfFileFn>(L"kernel32.dll", "MapViewOfFile");
    unmap_view_of_file = resolve_api<UnmapViewOfFileFn>(L"kernel32.dll", "UnmapViewOfFile");

    capture_stack = resolve_api<CaptureStackFn>(L"ntdll.dll", "RtlCaptureStackBackTrace");
    nt_read_file = resolve_api<NtReadFileFn>(L"ntdll.dll", "NtReadFile");
    nt_write_file = resolve_api<NtWriteFileFn>(L"ntdll.dll", "NtWriteFile");
    nt_device_io_control_file = resolve_api<NtDeviceIoControlFileFn>(
        L"ntdll.dll",
        "NtDeviceIoControlFile");
    nt_cancel_io_file_ex = resolve_api<NtCancelIoFileExFn>(L"ntdll.dll", "NtCancelIoFileEx");
    nt_create_file = resolve_api<NtCreateFileFn>(L"ntdll.dll", "NtCreateFile");
    nt_open_file = resolve_api<NtOpenFileFn>(L"ntdll.dll", "NtOpenFile");
    rtl_nt_status_to_dos_error = resolve_api<RtlNtStatusToDosErrorFn>(
        L"ntdll.dll",
        "RtlNtStatusToDosError");

    return recv != nullptr && send != nullptr && wsa_recv != nullptr && wsa_send != nullptr &&
        wsa_get_overlapped_result != nullptr && wsa_get_last_error != nullptr &&
        wsa_set_last_error != nullptr && get_last_error != nullptr && set_last_error != nullptr &&
        wait_for_single_object != nullptr && capture_stack != nullptr &&
        nt_read_file != nullptr && nt_write_file != nullptr &&
        rtl_nt_status_to_dos_error != nullptr && get_proc_address != nullptr;
}

} // namespace yddr::winapi
