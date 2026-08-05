#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winternl.h>

namespace yddr::winapi {

class HookCatalog;
struct RealApis;

BOOL WINAPI hook_read_file(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) noexcept;
BOOL WINAPI hook_write_file(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) noexcept;
BOOL WINAPI hook_get_overlapped_result(HANDLE, LPOVERLAPPED, LPDWORD, BOOL) noexcept;
BOOL WINAPI hook_get_queued_completion_status(
    HANDLE,
    LPDWORD,
    PULONG_PTR,
    LPOVERLAPPED*,
    DWORD) noexcept;
BOOL WINAPI hook_get_queued_completion_status_ex(
    HANDLE,
    LPOVERLAPPED_ENTRY,
    ULONG,
    PULONG,
    DWORD,
    BOOL) noexcept;
HANDLE WINAPI hook_create_io_completion_port(HANDLE, HANDLE, ULONG_PTR, DWORD) noexcept;
BOOL WINAPI hook_post_queued_completion_status(HANDLE, DWORD, ULONG_PTR, LPOVERLAPPED) noexcept;
BOOL WINAPI hook_device_io_control(
    HANDLE,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPOVERLAPPED) noexcept;
BOOL WINAPI hook_cancel_io(HANDLE) noexcept;
BOOL WINAPI hook_cancel_io_ex(HANDLE, LPOVERLAPPED) noexcept;
HANDLE WINAPI hook_create_file_w(
    LPCWSTR,
    DWORD,
    DWORD,
    LPSECURITY_ATTRIBUTES,
    DWORD,
    DWORD,
    HANDLE) noexcept;
BOOL WINAPI hook_close_handle(HANDLE) noexcept;

NTSTATUS NTAPI hook_nt_read_file(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG) noexcept;
NTSTATUS NTAPI hook_nt_write_file(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG) noexcept;
NTSTATUS NTAPI hook_nt_device_io_control_file(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    ULONG,
    PVOID,
    ULONG,
    PVOID,
    ULONG) noexcept;
NTSTATUS NTAPI hook_nt_cancel_io_file_ex(HANDLE, PIO_STATUS_BLOCK, PIO_STATUS_BLOCK) noexcept;
NTSTATUS NTAPI hook_nt_create_file(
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
    ULONG) noexcept;
NTSTATUS NTAPI hook_nt_open_file(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    ULONG,
    ULONG) noexcept;

void register_file_device_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
