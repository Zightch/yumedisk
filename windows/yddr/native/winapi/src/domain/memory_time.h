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

LPVOID WINAPI hook_virtual_alloc(LPVOID address, SIZE_T bytes, DWORD allocation_type, DWORD protect) noexcept;
BOOL WINAPI hook_virtual_free(LPVOID address, SIZE_T bytes, DWORD free_type) noexcept;
BOOL WINAPI hook_virtual_protect(LPVOID address, SIZE_T bytes, DWORD protect, PDWORD previous) noexcept;
HANDLE WINAPI hook_create_file_mapping_w(
    HANDLE file,
    LPSECURITY_ATTRIBUTES attributes,
    DWORD protect,
    DWORD maximum_high,
    DWORD maximum_low,
    LPCWSTR name) noexcept;
LPVOID WINAPI hook_map_view_of_file(
    HANDLE mapping,
    DWORD access,
    DWORD offset_high,
    DWORD offset_low,
    SIZE_T bytes) noexcept;
BOOL WINAPI hook_unmap_view_of_file(LPCVOID address) noexcept;

void register_memory_time_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
