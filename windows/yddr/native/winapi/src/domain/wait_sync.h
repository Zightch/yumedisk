#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

namespace yddr::winapi {

class HookCatalog;
struct RealApis;

DWORD WINAPI hook_wait_for_single_object(HANDLE handle, DWORD milliseconds) noexcept;
DWORD WINAPI hook_wait_for_single_object_ex(HANDLE handle, DWORD milliseconds, BOOL alertable) noexcept;
DWORD WINAPI hook_wait_for_multiple_objects(
    DWORD count,
    const HANDLE* handles,
    BOOL wait_all,
    DWORD milliseconds) noexcept;
DWORD WINAPI hook_wait_for_multiple_objects_ex(
    DWORD count,
    const HANDLE* handles,
    BOOL wait_all,
    DWORD milliseconds,
    BOOL alertable) noexcept;
VOID WINAPI hook_sleep(DWORD milliseconds) noexcept;
DWORD WINAPI hook_sleep_ex(DWORD milliseconds, BOOL alertable) noexcept;
BOOL WINAPI hook_set_event(HANDLE handle) noexcept;
BOOL WINAPI hook_reset_event(HANDLE handle) noexcept;

void register_wait_sync_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
