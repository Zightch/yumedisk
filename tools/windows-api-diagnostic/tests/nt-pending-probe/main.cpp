#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>

extern "C" __declspec(dllimport) NTSTATUS NTAPI NtReadFile(
    HANDLE file_handle,
    HANDLE event,
    PVOID apc_routine,
    PVOID apc_context,
    PIO_STATUS_BLOCK io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key);
namespace {

constexpr NTSTATUS kStatusPending = static_cast<NTSTATUS>(0x00000103L);
constexpr DWORD kProbeTimeoutMilliseconds = 5000;
constexpr DWORD kClientWriteDelayMilliseconds = 200;
constexpr char kPayload[] = "yumedisk-native-pending-probe";

bool nt_success(NTSTATUS status) {
    return status >= 0;
}

void print_status(const char* event, NTSTATUS status, ULONG_PTR information) {
    std::cout << "event=" << event
              << " status=0x" << std::hex << std::setw(8) << std::setfill('0')
              << static_cast<uint32_t>(status)
              << std::dec << " information=" << information << '\n';
}

} // namespace

int wmain() {
    std::wstring pipe_name = L"\\\\.\\pipe\\yumedisk-nt-pending-probe-" +
        std::to_wstring(GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        4096,
        4096,
        0,
        nullptr);
    if (server == INVALID_HANDLE_VALUE) {
        std::cerr << "event=probe_error stage=CreateNamedPipeW error=" << GetLastError() << '\n';
        return 1;
    }

    HANDLE connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connect_event == nullptr) {
        std::cerr << "event=probe_error stage=CreateEventW_connect error=" << GetLastError() << '\n';
        CloseHandle(server);
        return 1;
    }

    std::atomic<DWORD> client_error{ERROR_SUCCESS};
    std::thread client([&pipe_name, &client_error]() {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        for (DWORD attempt = 0; attempt < 20; ++attempt) {
            pipe = CreateFileW(
                pipe_name.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                break;
            }
            DWORD error = GetLastError();
            if (error != ERROR_PIPE_BUSY) {
                client_error.store(error, std::memory_order_release);
                return;
            }
            WaitNamedPipeW(pipe_name.c_str(), 100);
        }
        if (pipe == INVALID_HANDLE_VALUE) {
            client_error.store(GetLastError(), std::memory_order_release);
            return;
        }

        Sleep(kClientWriteDelayMilliseconds);
        DWORD written = 0;
        if (WriteFile(
                pipe,
                kPayload,
                static_cast<DWORD>(sizeof(kPayload) - 1),
                &written,
                nullptr) == FALSE ||
            written != sizeof(kPayload) - 1) {
            client_error.store(GetLastError(), std::memory_order_release);
        }
        CloseHandle(pipe);
    });

    OVERLAPPED connect_overlapped{};
    connect_overlapped.hEvent = connect_event;
    BOOL connected = ConnectNamedPipe(server, &connect_overlapped);
    DWORD connect_error = connected == FALSE ? GetLastError() : ERROR_SUCCESS;
    bool connection_ready = connected != FALSE || connect_error == ERROR_PIPE_CONNECTED;
    if (!connection_ready && connect_error == ERROR_IO_PENDING) {
        connection_ready = WaitForSingleObject(connect_event, kProbeTimeoutMilliseconds) ==
            WAIT_OBJECT_0;
    }

    int result = 0;
    if (!connection_ready) {
        std::cerr << "event=probe_error stage=ConnectNamedPipe error=" << connect_error << '\n';
        result = 1;
    } else {
        HANDLE read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (read_event == nullptr) {
            std::cerr << "event=probe_error stage=CreateEventW_read error=" << GetLastError() << '\n';
            result = 1;
        } else {
            char buffer[128]{};
            IO_STATUS_BLOCK io_status{};
            io_status.Status = kStatusPending;
            NTSTATUS status = NtReadFile(
                server,
                read_event,
                nullptr,
                nullptr,
                &io_status,
                buffer,
                static_cast<ULONG>(sizeof(buffer)),
                nullptr,
                nullptr);
            print_status("nt_submit", status, io_status.Information);
            if (status != kStatusPending) {
                std::cerr << "event=probe_error stage=NtReadFile expected=STATUS_PENDING\n";
                result = 1;
            } else {
                DWORD wait_result = WaitForSingleObject(read_event, kProbeTimeoutMilliseconds);
                print_status("nt_completion", io_status.Status, io_status.Information);
                std::cout << "event=nt_wait return=" << wait_result << '\n';
                if (wait_result != WAIT_OBJECT_0 || !nt_success(io_status.Status) ||
                    io_status.Information != sizeof(kPayload) - 1) {
                    result = 1;
                }
            }
            ULONG mapped_pending = RtlNtStatusToDosError(kStatusPending);
            std::cout << "event=synthetic_pending_mapping ntstatus=0x00000103 win32="
                      << mapped_pending << '\n';
            if (mapped_pending != ERROR_IO_PENDING) {
                result = 1;
            }
            CloseHandle(read_event);
        }
    }

    client.join();
    DWORD observed_client_error = client_error.load(std::memory_order_acquire);
    if (observed_client_error != ERROR_SUCCESS) {
        std::cerr << "event=probe_error stage=client error=" << observed_client_error << '\n';
        result = 1;
    }
    CloseHandle(connect_event);
    DisconnectNamedPipe(server);
    CloseHandle(server);
    std::cout << "event=probe_end result=" << (result == 0 ? "ok" : "failed") << '\n';
    return result;
}
