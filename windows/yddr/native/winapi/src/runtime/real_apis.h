#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <winternl.h>

namespace yddr::winapi {

using RecvFn = int(WSAAPI*)(SOCKET, char*, int, int);
using SendFn = int(WSAAPI*)(SOCKET, const char*, int, int);
using WsaRecvFn = int(WSAAPI*)(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaSendFn = int(WSAAPI*)(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    DWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaGetOverlappedResultFn = BOOL(WSAAPI*)(
    SOCKET,
    LPWSAOVERLAPPED,
    LPDWORD,
    BOOL,
    LPDWORD);
using ConnectFn = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using SocketShutdownFn = int(WSAAPI*)(SOCKET, int);
using CloseSocketFn = int(WSAAPI*)(SOCKET);
using WsaIoctlFn = int(WSAAPI*)(
    SOCKET,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using SelectFn = int(WSAAPI*)(int, fd_set*, fd_set*, fd_set*, const timeval*);
using IoctlSocketFn = int(WSAAPI*)(SOCKET, long, u_long*);
using WsaGetLastErrorFn = int(WSAAPI*)();
using WsaSetLastErrorFn = void(WSAAPI*)(int);

using GetLastErrorFn = DWORD(WINAPI*)();
using SetLastErrorFn = void(WINAPI*)(DWORD);
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using WriteFileFn = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using GetOverlappedResultFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
using GetQueuedCompletionStatusFn = BOOL(WINAPI*)(
    HANDLE,
    LPDWORD,
    PULONG_PTR,
    LPOVERLAPPED*,
    DWORD);
using GetQueuedCompletionStatusExFn = BOOL(WINAPI*)(
    HANDLE,
    LPOVERLAPPED_ENTRY,
    ULONG,
    PULONG,
    DWORD,
    BOOL);
using CreateIoCompletionPortFn = HANDLE(WINAPI*)(HANDLE, HANDLE, ULONG_PTR, DWORD);
using PostQueuedCompletionStatusFn = BOOL(WINAPI*)(HANDLE, DWORD, ULONG_PTR, LPOVERLAPPED);
using DeviceIoControlFn = BOOL(WINAPI*)(
    HANDLE,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPOVERLAPPED);
using CancelIoFn = BOOL(WINAPI*)(HANDLE);
using CancelIoExFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED);
using CreateFileWFn = HANDLE(WINAPI*)(
    LPCWSTR,
    DWORD,
    DWORD,
    LPSECURITY_ATTRIBUTES,
    DWORD,
    DWORD,
    HANDLE);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);

using WaitForSingleObjectFn = DWORD(WINAPI*)(HANDLE, DWORD);
using WaitForSingleObjectExFn = DWORD(WINAPI*)(HANDLE, DWORD, BOOL);
using WaitForMultipleObjectsFn = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD);
using WaitForMultipleObjectsExFn = DWORD(WINAPI*)(DWORD, const HANDLE*, BOOL, DWORD, BOOL);
using SleepFn = VOID(WINAPI*)(DWORD);
using SleepExFn = DWORD(WINAPI*)(DWORD, BOOL);
using SetEventFn = BOOL(WINAPI*)(HANDLE);
using ResetEventFn = BOOL(WINAPI*)(HANDLE);

using CreateThreadFn = HANDLE(WINAPI*)(
    LPSECURITY_ATTRIBUTES,
    SIZE_T,
    LPTHREAD_START_ROUTINE,
    LPVOID,
    DWORD,
    LPDWORD);
using TerminateProcessFn = BOOL(WINAPI*)(HANDLE, UINT);
using ExitProcessFn = VOID(WINAPI*)(UINT);

using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using FreeLibraryFn = BOOL(WINAPI*)(HMODULE);
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
using LdrGetProcedureAddressFn = NTSTATUS(NTAPI*)(PVOID, PANSI_STRING, ULONG, PVOID*);
using AddVectoredExceptionHandlerFn = PVOID(WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
using SetUnhandledExceptionFilterFn = LPTOP_LEVEL_EXCEPTION_FILTER(WINAPI*)(
    LPTOP_LEVEL_EXCEPTION_FILTER);

using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using VirtualFreeFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);
using CreateFileMappingWFn = HANDLE(WINAPI*)(
    HANDLE,
    LPSECURITY_ATTRIBUTES,
    DWORD,
    DWORD,
    DWORD,
    LPCWSTR);
using MapViewOfFileFn = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
using UnmapViewOfFileFn = BOOL(WINAPI*)(LPCVOID);

using CaptureStackFn = USHORT(WINAPI*)(ULONG, ULONG, PVOID*, PULONG);
using NtReadFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
using NtWriteFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
using NtDeviceIoControlFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    ULONG,
    PVOID,
    ULONG,
    PVOID,
    ULONG);
using NtCancelIoFileExFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PIO_STATUS_BLOCK);
using NtCreateFileFn = NTSTATUS(NTAPI*)(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    PLARGE_INTEGER,
    ULONG,
    ULONG,
    ULONG,
    ULONG,
    PVOID,
    ULONG);
using NtOpenFileFn = NTSTATUS(NTAPI*)(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    ULONG,
    ULONG);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(NTSTATUS);

struct RealApis final {
    RecvFn recv = nullptr;
    SendFn send = nullptr;
    WsaRecvFn wsa_recv = nullptr;
    WsaSendFn wsa_send = nullptr;
    WsaGetOverlappedResultFn wsa_get_overlapped_result = nullptr;
    ConnectFn connect = nullptr;
    SocketShutdownFn socket_shutdown = nullptr;
    CloseSocketFn close_socket = nullptr;
    WsaIoctlFn wsa_ioctl = nullptr;
    SelectFn select = nullptr;
    IoctlSocketFn ioctl_socket = nullptr;
    WsaGetLastErrorFn wsa_get_last_error = nullptr;
    WsaSetLastErrorFn wsa_set_last_error = nullptr;

    GetLastErrorFn get_last_error = nullptr;
    SetLastErrorFn set_last_error = nullptr;
    ReadFileFn read_file = nullptr;
    WriteFileFn write_file = nullptr;
    GetOverlappedResultFn get_overlapped_result = nullptr;
    GetQueuedCompletionStatusFn get_queued_completion_status = nullptr;
    GetQueuedCompletionStatusExFn get_queued_completion_status_ex = nullptr;
    CreateIoCompletionPortFn create_io_completion_port = nullptr;
    PostQueuedCompletionStatusFn post_queued_completion_status = nullptr;
    DeviceIoControlFn device_io_control = nullptr;
    CancelIoFn cancel_io = nullptr;
    CancelIoExFn cancel_io_ex = nullptr;
    CreateFileWFn create_file_w = nullptr;
    CloseHandleFn close_handle = nullptr;

    WaitForSingleObjectFn wait_for_single_object = nullptr;
    WaitForSingleObjectExFn wait_for_single_object_ex = nullptr;
    WaitForMultipleObjectsFn wait_for_multiple_objects = nullptr;
    WaitForMultipleObjectsExFn wait_for_multiple_objects_ex = nullptr;
    SleepFn sleep = nullptr;
    SleepExFn sleep_ex = nullptr;
    SetEventFn set_event = nullptr;
    ResetEventFn reset_event = nullptr;

    CreateThreadFn create_thread = nullptr;
    TerminateProcessFn terminate_process = nullptr;
    ExitProcessFn exit_process = nullptr;

    LoadLibraryExWFn load_library_ex_w = nullptr;
    FreeLibraryFn free_library = nullptr;
    GetProcAddressFn get_proc_address = nullptr;
    LdrGetProcedureAddressFn ldr_get_procedure_address = nullptr;
    AddVectoredExceptionHandlerFn add_vectored_exception_handler = nullptr;
    SetUnhandledExceptionFilterFn set_unhandled_exception_filter = nullptr;

    VirtualAllocFn virtual_alloc = nullptr;
    VirtualFreeFn virtual_free = nullptr;
    VirtualProtectFn virtual_protect = nullptr;
    CreateFileMappingWFn create_file_mapping_w = nullptr;
    MapViewOfFileFn map_view_of_file = nullptr;
    UnmapViewOfFileFn unmap_view_of_file = nullptr;

    CaptureStackFn capture_stack = nullptr;
    NtReadFileFn nt_read_file = nullptr;
    NtWriteFileFn nt_write_file = nullptr;
    NtDeviceIoControlFileFn nt_device_io_control_file = nullptr;
    NtCancelIoFileExFn nt_cancel_io_file_ex = nullptr;
    NtCreateFileFn nt_create_file = nullptr;
    NtOpenFileFn nt_open_file = nullptr;
    RtlNtStatusToDosErrorFn rtl_nt_status_to_dos_error = nullptr;

    bool resolve() noexcept;
};

} // namespace yddr::winapi
