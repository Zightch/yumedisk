#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>

namespace yddr::winapi {

int WSAAPI hook_recv(SOCKET socket, char* buffer, int length, int flags) noexcept;
int WSAAPI hook_send(SOCKET socket, const char* buffer, int length, int flags) noexcept;
int WSAAPI hook_wsa_recv(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD received,
    LPDWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept;
int WSAAPI hook_wsa_send(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD sent,
    DWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept;
BOOL WSAAPI hook_wsa_get_overlapped_result(
    SOCKET socket,
    LPWSAOVERLAPPED overlapped,
    LPDWORD transferred,
    BOOL wait,
    LPDWORD flags) noexcept;

} // namespace yddr::winapi
