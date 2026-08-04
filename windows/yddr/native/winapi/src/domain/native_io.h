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

NTSTATUS NTAPI hook_nt_read_file(
    HANDLE handle,
    HANDLE event,
    PIO_APC_ROUTINE apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) noexcept;
NTSTATUS NTAPI hook_nt_write_file(
    HANDLE handle,
    HANDLE event,
    PIO_APC_ROUTINE apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) noexcept;
DWORD WINAPI hook_wait_for_single_object(HANDLE handle, DWORD milliseconds) noexcept;

} // namespace yddr::winapi
