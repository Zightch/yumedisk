#pragma once

#include "domain/native_io.h"
#include "domain/file_device/device_command.h"
#include "yddr_winapi.h"

#include <cstdint>

namespace yddr::winapi {

class Observer;

namespace file_device {

inline constexpr NTSTATUS kStatusNotImplemented = static_cast<NTSTATUS>(0xC0000002UL);

DWORD safe_read_dword(const DWORD* value) noexcept;
ULONG safe_read_ulong(const ULONG* value) noexcept;
ULONG_PTR safe_read_ulong_ptr(const ULONG_PTR* value) noexcept;
HANDLE safe_read_handle(const HANDLE* value) noexcept;
LPOVERLAPPED safe_read_overlapped(LPOVERLAPPED const* value) noexcept;
uint64_t read_offset(const LARGE_INTEGER* offset) noexcept;

void attach_completion(
    Observer& observer,
    YddrWinApiEvent* event,
    uintptr_t key,
    uint64_t completed_qpc) noexcept;
void finish_file_event(
    Observer& observer,
    YddrWinApiEvent* event,
    DWORD last_error,
    int wsa_error,
    bool capture) noexcept;
void observe_win32_submission(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    LPOVERLAPPED overlapped,
    BOOL result,
    DWORD last_error,
    int wsa_error,
    uint32_t requested_bytes,
    uint32_t completed_bytes,
    uint32_t control_code,
    DeviceCommand device_command,
    uint64_t auxiliary) noexcept;
void observe_native_submission(
    Observer& observer,
    uint16_t api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    HANDLE completion_event,
    PVOID completion_context,
    bool synchronous_candidate,
    PIO_STATUS_BLOCK io_status_block,
    ULONG length,
    uint32_t control_code,
    DeviceCommand device_command,
    uint64_t auxiliary,
    NTSTATUS status,
    DWORD last_error,
    int wsa_error) noexcept;

} // namespace file_device
} // namespace yddr::winapi
