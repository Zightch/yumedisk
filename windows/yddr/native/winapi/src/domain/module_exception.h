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

HMODULE WINAPI hook_load_library_ex_w(LPCWSTR path, HANDLE file, DWORD flags) noexcept;
BOOL WINAPI hook_free_library(HMODULE module) noexcept;
FARPROC WINAPI hook_get_proc_address(HMODULE module, LPCSTR name) noexcept;
NTSTATUS NTAPI hook_ldr_get_procedure_address(
    PVOID module,
    PANSI_STRING name,
    ULONG ordinal,
    PVOID* address) noexcept;
PVOID WINAPI hook_add_vectored_exception_handler(
    ULONG first,
    PVECTORED_EXCEPTION_HANDLER handler) noexcept;
LPTOP_LEVEL_EXCEPTION_FILTER WINAPI hook_set_unhandled_exception_filter(
    LPTOP_LEVEL_EXCEPTION_FILTER filter) noexcept;

void register_module_exception_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
