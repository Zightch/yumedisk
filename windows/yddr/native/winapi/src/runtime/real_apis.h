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
using WsaGetLastErrorFn = int(WSAAPI*)();
using WsaSetLastErrorFn = void(WSAAPI*)(int);
using GetLastErrorFn = DWORD(WINAPI*)();
using SetLastErrorFn = void(WINAPI*)(DWORD);
using WaitForSingleObjectFn = DWORD(WINAPI*)(HANDLE, DWORD);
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
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(NTSTATUS);

struct RealApis final {
    RecvFn recv = nullptr;
    SendFn send = nullptr;
    WsaRecvFn wsa_recv = nullptr;
    WsaSendFn wsa_send = nullptr;
    WsaGetOverlappedResultFn wsa_get_overlapped_result = nullptr;
    WsaGetLastErrorFn wsa_get_last_error = nullptr;
    WsaSetLastErrorFn wsa_set_last_error = nullptr;
    GetLastErrorFn get_last_error = nullptr;
    SetLastErrorFn set_last_error = nullptr;
    WaitForSingleObjectFn wait_for_single_object = nullptr;
    CaptureStackFn capture_stack = nullptr;
    NtReadFileFn nt_read_file = nullptr;
    NtWriteFileFn nt_write_file = nullptr;
    RtlNtStatusToDosErrorFn rtl_nt_status_to_dos_error = nullptr;

    bool resolve() noexcept;
};

} // namespace yddr::winapi
