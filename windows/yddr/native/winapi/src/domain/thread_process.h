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

HANDLE WINAPI hook_create_thread(
    LPSECURITY_ATTRIBUTES,
    SIZE_T,
    LPTHREAD_START_ROUTINE,
    LPVOID,
    DWORD,
    LPDWORD) noexcept;
BOOL WINAPI hook_terminate_process(HANDLE process, UINT exit_code) noexcept;
VOID WINAPI hook_exit_process(UINT exit_code) noexcept;

void register_thread_process_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
