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

class HookCatalog;
struct RealApis;

DWORD WINAPI hook_get_last_error() noexcept;
int WSAAPI hook_wsa_get_last_error() noexcept;
ULONG NTAPI hook_rtl_nt_status_to_dos_error(NTSTATUS status) noexcept;
void register_error_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
