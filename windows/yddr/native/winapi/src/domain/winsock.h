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

class HookCatalog;
struct RealApis;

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
int WSAAPI hook_connect(SOCKET socket, const sockaddr* address, int address_length) noexcept;
int WSAAPI hook_socket_shutdown(SOCKET socket, int how) noexcept;
int WSAAPI hook_close_socket(SOCKET socket) noexcept;
int WSAAPI hook_wsa_ioctl(
    SOCKET socket,
    DWORD control_code,
    LPVOID input,
    DWORD input_bytes,
    LPVOID output,
    DWORD output_bytes,
    LPDWORD bytes_returned,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) noexcept;
int WSAAPI hook_select(
    int ignored,
    fd_set* read_set,
    fd_set* write_set,
    fd_set* except_set,
    const timeval* timeout) noexcept;
int WSAAPI hook_ioctl_socket(SOCKET socket, long command, u_long* argument) noexcept;

void register_network_hooks(HookCatalog& catalog, RealApis& real) noexcept;

} // namespace yddr::winapi
