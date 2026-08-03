#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "diagnostic_event.h"

#include <windows.h>
#include <winternl.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <dbghelp.h>
#include <delayimp.h>
#include <psapi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

namespace {

constexpr size_t kEventRingCapacity = 16384;
constexpr size_t kPendingCapacity = 1024;
constexpr size_t kHandleContextCapacity = 512;
constexpr uint64_t kIncidentWindowMilliseconds = 3000;
constexpr uint64_t kSlowCallMilliseconds = 100;
constexpr uint64_t kSlowIncidentMilliseconds = 1000;
constexpr DWORD kScannerPeriodMilliseconds = 1000;
constexpr int kErrorIoIncomplete = ERROR_IO_INCOMPLETE;
constexpr int kErrorTimeout = ERROR_TIMEOUT;
constexpr int kWsaWouldBlock = WSAEWOULDBLOCK;
constexpr int kWsaIoIncomplete = WSA_IO_INCOMPLETE;

constexpr wchar_t kDiagnosticDirectoryVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_DIR";
constexpr wchar_t kReadyEventVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_READY_EVENT";
constexpr wchar_t kFailedEventVariable[] = L"YUMEDISK_WINAPI_DIAGNOSTIC_FAILED_EVENT";

using RecvFn = int(WSAAPI*)(SOCKET, char*, int, int);
using SendFn = int(WSAAPI*)(SOCKET, const char*, int, int);
using WsaRecvFn = int(WSAAPI*)(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaSendFn = int(WSAAPI*)(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    DWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaGetOverlappedResultFn = BOOL(WSAAPI*)(
    SOCKET,
    LPWSAOVERLAPPED,
    LPDWORD,
    BOOL,
    LPDWORD);
using GetOverlappedResultFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
using GetQueuedCompletionStatusFn = BOOL(WINAPI*)(
    HANDLE,
    LPDWORD,
    PULONG_PTR,
    LPOVERLAPPED*,
    DWORD);
using GetQueuedCompletionStatusExFn = BOOL(WINAPI*)(
    HANDLE,
    LPOVERLAPPED_ENTRY,
    ULONG,
    PULONG,
    DWORD,
    BOOL);
using ConnectFn = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using ShutdownFn = int(WSAAPI*)(SOCKET, int);
using CloseSocketFn = int(WSAAPI*)(SOCKET);
using WsaIoctlFn = int(WSAAPI*)(
    SOCKET,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaGetLastErrorFn = int(WSAAPI*)();
using WsaSetLastErrorFn = void(WSAAPI*)(int);

using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using WriteFileFn = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using ReadFileExFn = BOOL(WINAPI*)(
    HANDLE,
    LPVOID,
    DWORD,
    LPOVERLAPPED,
    LPOVERLAPPED_COMPLETION_ROUTINE);
using WriteFileExFn = BOOL(WINAPI*)(
    HANDLE,
    LPCVOID,
    DWORD,
    LPOVERLAPPED,
    LPOVERLAPPED_COMPLETION_ROUTINE);
using DeviceIoControlFn = BOOL(WINAPI*)(
    HANDLE,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPOVERLAPPED);
using CancelIoExFn = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED);
using CreateFileWFn = HANDLE(WINAPI*)(
    LPCWSTR,
    DWORD,
    DWORD,
    LPSECURITY_ATTRIBUTES,
    DWORD,
    DWORD,
    HANDLE);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
using GetLastErrorFn = DWORD(WINAPI*)();
using SetLastErrorFn = VOID(WINAPI*)(DWORD);
using CaptureStackFn = USHORT(WINAPI*)(ULONG, ULONG, PVOID*, PULONG);
using NtReadFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
using NtWriteFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
using NtDeviceIoControlFileFn = NTSTATUS(NTAPI*)(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PVOID,
    ULONG,
    PVOID,
    ULONG);
using NtCreateFileFn = NTSTATUS(NTAPI*)(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    PLARGE_INTEGER,
    ULONG,
    ULONG,
    ULONG,
    ULONG,
    PVOID,
    ULONG);
using NtOpenFileFn = NTSTATUS(NTAPI*)(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    ULONG,
    ULONG);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(NTSTATUS);
using WaitForSingleObjectFn = DWORD(WINAPI*)(HANDLE, DWORD);
using ExitProcessFn = VOID(WINAPI*)(UINT);
using CrtExitFn = void(__cdecl*)(int);

struct RealApis {
    RecvFn recv = nullptr;
    SendFn send = nullptr;
    WsaRecvFn wsa_recv = nullptr;
    WsaSendFn wsa_send = nullptr;
    WsaGetOverlappedResultFn wsa_get_overlapped_result = nullptr;
    GetOverlappedResultFn get_overlapped_result = nullptr;
    GetQueuedCompletionStatusFn get_queued_completion_status = nullptr;
    GetQueuedCompletionStatusExFn get_queued_completion_status_ex = nullptr;
    ConnectFn connect = nullptr;
    ShutdownFn shutdown = nullptr;
    CloseSocketFn close_socket = nullptr;
    WsaIoctlFn wsa_ioctl = nullptr;
    WsaGetLastErrorFn wsa_get_last_error = nullptr;
    WsaSetLastErrorFn wsa_set_last_error = nullptr;
    ReadFileFn read_file = nullptr;
    WriteFileFn write_file = nullptr;
    ReadFileExFn read_file_ex = nullptr;
    WriteFileExFn write_file_ex = nullptr;
    DeviceIoControlFn device_io_control = nullptr;
    CancelIoExFn cancel_io_ex = nullptr;
    CreateFileWFn create_file_w = nullptr;
    CloseHandleFn close_handle = nullptr;
    GetLastErrorFn get_last_error = nullptr;
    SetLastErrorFn set_last_error = nullptr;
    CaptureStackFn capture_stack = nullptr;
    NtReadFileFn nt_read_file = nullptr;
    NtWriteFileFn nt_write_file = nullptr;
    NtDeviceIoControlFileFn nt_device_io_control_file = nullptr;
    NtCreateFileFn nt_create_file = nullptr;
    NtOpenFileFn nt_open_file = nullptr;
    RtlNtStatusToDosErrorFn rtl_nt_status_to_dos_error = nullptr;
    WaitForSingleObjectFn wait_for_single_object = nullptr;
    ExitProcessFn exit_process = nullptr;
    CrtExitFn crt_exit = nullptr;
    CrtExitFn crt_immediate_exit = nullptr;
};

struct RingSlot {
    std::atomic<size_t> sequence{0};
    DiagnosticEvent event{};
};

struct PendingEntry {
    uintptr_t key = 0;
    uintptr_t object = 0;
    uintptr_t wait_object = 0;
    DiagnosticApi api = DiagnosticApi::None;
    uint64_t submitted_qpc = 0;
    uint32_t requested_bytes = 0;
    uint32_t thread_id = 0;
    bool completed_by_wait = false;
};

struct HandleContext {
    uintptr_t handle = 0;
    char path[240]{};
};

struct CompletionInfo {
    bool found = false;
    DiagnosticApi submit_api = DiagnosticApi::None;
    uintptr_t key = 0;
    uintptr_t object = 0;
    uintptr_t wait_object = 0;
    uint64_t submitted_qpc = 0;
    uint32_t requested_bytes = 0;
    uint32_t thread_id = 0;
};

HMODULE g_self_module = nullptr;
RealApis g_real;
std::unique_ptr<RingSlot[]> g_event_ring;
std::atomic<size_t> g_enqueue_position{0};
std::atomic<size_t> g_dequeue_position{0};
std::atomic<uint64_t> g_event_sequence{1};
std::atomic<uint64_t> g_dropped_events{0};
std::atomic<uint64_t> g_dropped_pending_entries{0};
std::atomic<uint64_t> g_incident_id{0};
std::atomic<uint64_t> g_incident_until_qpc{0};
std::atomic<bool> g_incident_end_emitted{true};
std::atomic_flag g_incident_lock = ATOMIC_FLAG_INIT;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_stop{false};
std::atomic<uint32_t> g_hook_count{0};
std::atomic<uint32_t> g_module_count{0};
std::atomic<uint32_t> g_wait_pending_count{0};
std::atomic<bool> g_exit_hook_installed{false};
std::atomic<bool> g_crt_exit_hook_installed{false};
HANDLE g_log_wake = nullptr;
HANDLE g_stop_event = nullptr;
HANDLE g_logger_ready = nullptr;
HANDLE g_logger_thread = nullptr;
HANDLE g_scanner_thread = nullptr;
uint64_t g_qpc_frequency = 1;
std::wstring g_log_directory;
std::wstring g_log_path;
std::wstring g_target_path;
std::wstring g_target_directory;
std::wstring g_diagnostic_path;

SRWLOCK g_pending_lock = SRWLOCK_INIT;
PendingEntry g_pending[kPendingCapacity];
SRWLOCK g_handle_context_lock = SRWLOCK_INIT;
HandleContext g_handle_contexts[kHandleContextCapacity];

thread_local bool g_inside_hook = false;

const char* api_name(DiagnosticApi api) {
    switch (api) {
    case DiagnosticApi::Recv:
        return "recv";
    case DiagnosticApi::Send:
        return "send";
    case DiagnosticApi::WsaRecv:
        return "WSARecv";
    case DiagnosticApi::WsaSend:
        return "WSASend";
    case DiagnosticApi::WsaGetOverlappedResult:
        return "WSAGetOverlappedResult";
    case DiagnosticApi::GetOverlappedResult:
        return "GetOverlappedResult";
    case DiagnosticApi::GetQueuedCompletionStatus:
        return "GetQueuedCompletionStatus";
    case DiagnosticApi::GetQueuedCompletionStatusEx:
        return "GetQueuedCompletionStatusEx";
    case DiagnosticApi::Connect:
        return "connect";
    case DiagnosticApi::Shutdown:
        return "shutdown";
    case DiagnosticApi::CloseSocket:
        return "closesocket";
    case DiagnosticApi::WsaIoctl:
        return "WSAIoctl";
    case DiagnosticApi::WsaGetLastError:
        return "WSAGetLastError";
    case DiagnosticApi::ReadFile:
        return "ReadFile";
    case DiagnosticApi::WriteFile:
        return "WriteFile";
    case DiagnosticApi::ReadFileEx:
        return "ReadFileEx";
    case DiagnosticApi::WriteFileEx:
        return "WriteFileEx";
    case DiagnosticApi::DeviceIoControl:
        return "DeviceIoControl";
    case DiagnosticApi::CancelIoEx:
        return "CancelIoEx";
    case DiagnosticApi::CreateFileW:
        return "CreateFileW";
    case DiagnosticApi::CloseHandle:
        return "CloseHandle";
    case DiagnosticApi::GetLastError:
        return "GetLastError";
    case DiagnosticApi::NtReadFile:
        return "NtReadFile";
    case DiagnosticApi::NtWriteFile:
        return "NtWriteFile";
    case DiagnosticApi::NtDeviceIoControlFile:
        return "NtDeviceIoControlFile";
    case DiagnosticApi::RtlNtStatusToDosError:
        return "RtlNtStatusToDosError";
    case DiagnosticApi::WaitForSingleObject:
        return "WaitForSingleObject";
    case DiagnosticApi::NtCreateFile:
        return "NtCreateFile";
    case DiagnosticApi::NtOpenFile:
        return "NtOpenFile";
    case DiagnosticApi::None:
    default:
        return "none";
    }
}

const char* event_kind_name(DiagnosticEventKind kind) {
    switch (kind) {
    case DiagnosticEventKind::ApiReturn:
        return "api_return";
    case DiagnosticEventKind::IncidentBegin:
        return "incident_begin";
    case DiagnosticEventKind::IncidentEnd:
        return "incident_end";
    case DiagnosticEventKind::Runtime:
        return "runtime";
    default:
        return "unknown";
    }
}

uint64_t qpc_now() {
    LARGE_INTEGER value{};
    if (QueryPerformanceCounter(&value) == FALSE) {
        return 0;
    }
    return static_cast<uint64_t>(value.QuadPart);
}

uint64_t qpc_to_microseconds(uint64_t ticks) {
    if (g_qpc_frequency == 0) {
        return ticks;
    }
    return (ticks * 1000000ULL) / g_qpc_frequency;
}

uint64_t elapsed_microseconds(uint64_t begin, uint64_t end) {
    return end >= begin ? qpc_to_microseconds(end - begin) : 0;
}

template <typename T>
T resolve_api(const wchar_t* module_name, const char* function_name) {
    HMODULE module = GetModuleHandleW(module_name);
    if (module == nullptr) {
        module = LoadLibraryW(module_name);
    }
    if (module == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<T>(GetProcAddress(module, function_name));
}

std::wstring read_environment(const wchar_t* name) {
    DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) {
        return {};
    }
    std::wstring value(required, L'\0');
    DWORD length = GetEnvironmentVariableW(name, value.data(), required);
    if (length == 0) {
        return {};
    }
    value.resize(length);
    return value;
}

std::string utf8_from_wide(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    int required = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        value.data(),
        static_cast<int>(value.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (required <= 0) {
        required = WideCharToMultiByte(
            CP_UTF8,
            0,
            value.data(),
            static_cast<int>(value.size()),
            nullptr,
            0,
            nullptr,
            nullptr);
    }
    if (required <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(required), '\0');
    if (WideCharToMultiByte(
            CP_UTF8,
            0,
            value.data(),
            static_cast<int>(value.size()),
            result.data(),
            required,
            nullptr,
            nullptr) <= 0) {
        return {};
    }
    return result;
}

void copy_note(char* destination, size_t capacity, const char* source) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    if (source == nullptr) {
        destination[0] = '\0';
        return;
    }
    size_t length = strnlen_s(source, capacity - 1);
    for (size_t index = 0; index < length; ++index) {
        char value = source[index];
        destination[index] = (value == '\r' || value == '\n' || value == '\t') ? ' ' : value;
    }
    destination[length] = '\0';
}

bool enqueue_event(const DiagnosticEvent& event) {
    if (!g_event_ring) {
        return false;
    }

    size_t position = g_enqueue_position.load(std::memory_order_relaxed);
    for (;;) {
        RingSlot& slot = g_event_ring[position % kEventRingCapacity];
        size_t sequence = slot.sequence.load(std::memory_order_acquire);
        intptr_t difference = static_cast<intptr_t>(sequence - position);
        if (difference == 0) {
            if (g_enqueue_position.compare_exchange_weak(
                    position,
                    position + 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                break;
            }
        } else if (difference < 0) {
            g_dropped_events.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            position = g_enqueue_position.load(std::memory_order_relaxed);
        }
    }

    RingSlot& slot = g_event_ring[position % kEventRingCapacity];
    DiagnosticEvent queued = event;
    queued.sequence = g_event_sequence.fetch_add(1, std::memory_order_relaxed);
    slot.event = queued;
    slot.sequence.store(position + 1, std::memory_order_release);
    if (g_log_wake != nullptr) {
        SetEvent(g_log_wake);
    }
    return true;
}

bool dequeue_event(DiagnosticEvent* event) {
    if (!g_event_ring || event == nullptr) {
        return false;
    }

    size_t position = g_dequeue_position.load(std::memory_order_relaxed);
    for (;;) {
        RingSlot& slot = g_event_ring[position % kEventRingCapacity];
        size_t sequence = slot.sequence.load(std::memory_order_acquire);
        intptr_t difference = static_cast<intptr_t>(sequence - (position + 1));
        if (difference == 0) {
            if (g_dequeue_position.compare_exchange_weak(
                    position,
                    position + 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                *event = slot.event;
                slot.sequence.store(position + kEventRingCapacity, std::memory_order_release);
                return true;
            }
        } else if (difference < 0) {
            return false;
        } else {
            position = g_dequeue_position.load(std::memory_order_relaxed);
        }
    }
}

void capture_stack(DiagnosticEvent* event) {
    if (event == nullptr) {
        return;
    }
    event->stack_count = 0;
    if (g_real.capture_stack == nullptr) {
        return;
    }
    ULONG hash = 0;
    USHORT count = g_real.capture_stack(
        2,
        YUME_DIAGNOSTIC_STACK_DEPTH,
        event->stack,
        &hash);
    event->stack_count = count;
}

bool is_benign_error(int32_t error, bool socket_error) {
    if (error == 0) {
        return true;
    }
    if (socket_error) {
        return error == kWsaWouldBlock || error == kWsaIoIncomplete || error == WSAETIMEDOUT;
    }
    return error == kErrorTimeout || error == kErrorIoIncomplete;
}

uint64_t begin_incident(const char* reason, uint64_t now) {
    uint64_t current_until = g_incident_until_qpc.load(std::memory_order_acquire);
    uint64_t current_id = g_incident_id.load(std::memory_order_acquire);
    if (now < current_until) {
        return current_id;
    }

    if (g_incident_lock.test_and_set(std::memory_order_acquire)) {
        return current_id;
    }

    current_until = g_incident_until_qpc.load(std::memory_order_relaxed);
    current_id = g_incident_id.load(std::memory_order_relaxed);
    if (now >= current_until) {
        current_id = g_incident_id.fetch_add(1, std::memory_order_relaxed) + 1;
        uint64_t window = (g_qpc_frequency * kIncidentWindowMilliseconds) / 1000ULL;
        if (window == 0) {
            window = 1;
        }
        g_incident_until_qpc.store(now + window, std::memory_order_release);
        g_incident_end_emitted.store(false, std::memory_order_release);

        DiagnosticEvent event{};
        event.kind = DiagnosticEventKind::IncidentBegin;
        event.api = DiagnosticApi::None;
        event.process_id = GetCurrentProcessId();
        event.thread_id = GetCurrentThreadId();
        event.incident_id = current_id;
        event.qpc_begin = now;
        event.qpc_end = now;
        copy_note(event.note, sizeof(event.note), reason);
        enqueue_event(event);
    }

    g_incident_lock.clear(std::memory_order_release);
    return current_id;
}

void make_runtime_event(const char* note) {
    DiagnosticEvent event{};
    event.kind = DiagnosticEventKind::Runtime;
    event.api = DiagnosticApi::None;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    event.incident_id = g_incident_id.load(std::memory_order_relaxed);
    event.qpc_begin = qpc_now();
    event.qpc_end = event.qpc_begin;
    copy_note(event.note, sizeof(event.note), note);
    enqueue_event(event);
}

void end_active_incident(const char* reason) {
    uint64_t incident = g_incident_id.load(std::memory_order_acquire);
    if (incident == 0 || g_incident_end_emitted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    uint64_t now = qpc_now();
    DiagnosticEvent event{};
    event.kind = DiagnosticEventKind::IncidentEnd;
    event.api = DiagnosticApi::None;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    event.incident_id = incident;
    event.qpc_begin = now;
    event.qpc_end = now;
    copy_note(event.note, sizeof(event.note), reason);
    enqueue_event(event);
}

void pending_add(
    uintptr_t key,
    uintptr_t object,
    DiagnosticApi api,
    uint64_t submitted_qpc,
    uint32_t requested,
    uintptr_t wait_object = 0,
    bool completed_by_wait = false) {
    if (key == 0) {
        return;
    }
    if (wait_object == 0) {
        wait_object = object;
    }
    AcquireSRWLockExclusive(&g_pending_lock);
    size_t empty = kPendingCapacity;
    for (size_t index = 0; index < kPendingCapacity; ++index) {
        if (g_pending[index].key == key) {
            empty = index;
            break;
        }
        if (empty == kPendingCapacity && g_pending[index].key == 0) {
            empty = index;
        }
    }
    if (empty != kPendingCapacity) {
        bool previously_completed_by_wait = g_pending[empty].key != 0 &&
            g_pending[empty].completed_by_wait;
        g_pending[empty].key = key;
        g_pending[empty].object = object;
        g_pending[empty].wait_object = wait_object;
        g_pending[empty].api = api;
        g_pending[empty].submitted_qpc = submitted_qpc;
        g_pending[empty].requested_bytes = requested;
        g_pending[empty].thread_id = GetCurrentThreadId();
        g_pending[empty].completed_by_wait = completed_by_wait;
        if (!previously_completed_by_wait && completed_by_wait) {
            g_wait_pending_count.fetch_add(1, std::memory_order_release);
        } else if (previously_completed_by_wait && !completed_by_wait) {
            g_wait_pending_count.fetch_sub(1, std::memory_order_release);
        }
    } else {
        g_dropped_pending_entries.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_pending_lock);
}

CompletionInfo pending_remove(uintptr_t key) {
    CompletionInfo result{};
    if (key == 0) {
        return result;
    }
    AcquireSRWLockExclusive(&g_pending_lock);
    for (size_t index = 0; index < kPendingCapacity; ++index) {
        if (g_pending[index].key == key) {
            result.found = true;
            result.submit_api = g_pending[index].api;
            result.key = g_pending[index].key;
            result.object = g_pending[index].object;
            result.wait_object = g_pending[index].wait_object;
            result.submitted_qpc = g_pending[index].submitted_qpc;
            result.requested_bytes = g_pending[index].requested_bytes;
            result.thread_id = g_pending[index].thread_id;
            if (g_pending[index].completed_by_wait) {
                g_wait_pending_count.fetch_sub(1, std::memory_order_release);
            }
            g_pending[index] = PendingEntry{};
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_pending_lock);
    return result;
}

CompletionInfo pending_lookup(uintptr_t key) {
    CompletionInfo result{};
    if (key == 0) {
        return result;
    }
    AcquireSRWLockShared(&g_pending_lock);
    for (size_t index = 0; index < kPendingCapacity; ++index) {
        if (g_pending[index].key == key) {
            result.found = true;
            result.submit_api = g_pending[index].api;
            result.key = g_pending[index].key;
            result.object = g_pending[index].object;
            result.wait_object = g_pending[index].wait_object;
            result.submitted_qpc = g_pending[index].submitted_qpc;
            result.requested_bytes = g_pending[index].requested_bytes;
            result.thread_id = g_pending[index].thread_id;
            break;
        }
    }
    ReleaseSRWLockShared(&g_pending_lock);
    return result;
}

CompletionInfo pending_remove_for_wait_object(uintptr_t wait_object, uint32_t thread_id) {
    CompletionInfo result{};
    if (wait_object == 0) {
        return result;
    }

    AcquireSRWLockExclusive(&g_pending_lock);
    size_t selected = kPendingCapacity;
    bool selected_same_thread = false;
    uint64_t selected_qpc = UINT64_MAX;
    for (size_t index = 0; index < kPendingCapacity; ++index) {
        const PendingEntry& candidate = g_pending[index];
        if (candidate.key == 0 || !candidate.completed_by_wait ||
            candidate.wait_object != wait_object) {
            continue;
        }
        bool same_thread = candidate.thread_id == thread_id;
        if (selected == kPendingCapacity ||
            (same_thread && !selected_same_thread) ||
            (same_thread == selected_same_thread && candidate.submitted_qpc < selected_qpc)) {
            selected = index;
            selected_same_thread = same_thread;
            selected_qpc = candidate.submitted_qpc;
        }
    }
    if (selected != kPendingCapacity) {
        result.found = true;
        result.submit_api = g_pending[selected].api;
        result.key = g_pending[selected].key;
        result.object = g_pending[selected].object;
        result.wait_object = g_pending[selected].wait_object;
        result.submitted_qpc = g_pending[selected].submitted_qpc;
        result.requested_bytes = g_pending[selected].requested_bytes;
        result.thread_id = g_pending[selected].thread_id;
        g_wait_pending_count.fetch_sub(1, std::memory_order_release);
        g_pending[selected] = PendingEntry{};
    }
    ReleaseSRWLockExclusive(&g_pending_lock);
    return result;
}

void set_handle_context_utf8(HANDLE handle, const char* path) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE || path == nullptr) {
        return;
    }
    AcquireSRWLockExclusive(&g_handle_context_lock);
    size_t slot = kHandleContextCapacity;
    for (size_t index = 0; index < kHandleContextCapacity; ++index) {
        if (g_handle_contexts[index].handle == reinterpret_cast<uintptr_t>(handle)) {
            slot = index;
            break;
        }
        if (slot == kHandleContextCapacity && g_handle_contexts[index].handle == 0) {
            slot = index;
        }
    }
    if (slot == kHandleContextCapacity) {
        slot = (reinterpret_cast<uintptr_t>(handle) >> 4) % kHandleContextCapacity;
    }
    g_handle_contexts[slot].handle = reinterpret_cast<uintptr_t>(handle);
    size_t length = strnlen_s(path, sizeof(g_handle_contexts[slot].path) - 1);
    memcpy(g_handle_contexts[slot].path, path, length);
    g_handle_contexts[slot].path[length] = '\0';
    ReleaseSRWLockExclusive(&g_handle_context_lock);
}

void set_handle_context(HANDLE handle, const wchar_t* path) {
    if (path == nullptr) {
        return;
    }
    std::string utf8 = utf8_from_wide(std::wstring(path));
    set_handle_context_utf8(handle, utf8.c_str());
}

size_t copy_object_path(
    POBJECT_ATTRIBUTES attributes,
    wchar_t* destination,
    size_t capacity) {
    if (attributes == nullptr || destination == nullptr || capacity == 0) {
        return 0;
    }
    __try {
        const UNICODE_STRING* object_name = attributes->ObjectName;
        if (object_name == nullptr || object_name->Buffer == nullptr || object_name->Length == 0) {
            return 0;
        }
        size_t characters = object_name->Length / sizeof(wchar_t);
        if (characters == 0) {
            return 0;
        }
        size_t copied = characters < capacity - 1 ? characters : capacity - 1;
        memcpy(destination, object_name->Buffer, copied * sizeof(wchar_t));
        destination[copied] = L'\0';
        return copied;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::string object_path_from_attributes(POBJECT_ATTRIBUTES attributes) {
    wchar_t path[4096]{};
    size_t length = copy_object_path(attributes, path, _countof(path));
    return length == 0 ? std::string{} : utf8_from_wide(std::wstring(path, length));
}

HANDLE safe_read_handle(PHANDLE value) {
    if (value == nullptr) {
        return nullptr;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

struct NativeIoStatus {
    bool valid = false;
    NTSTATUS status = 0;
    ULONG_PTR information = 0;
};

NativeIoStatus safe_read_native_io_status(PVOID value) {
    NativeIoStatus result{};
    if (value == nullptr) {
        return result;
    }
    __try {
        const IO_STATUS_BLOCK* io_status = static_cast<const IO_STATUS_BLOCK*>(value);
        result.valid = true;
        result.status = io_status->Status;
        result.information = io_status->Information;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return NativeIoStatus{};
    }
    return result;
}

void clear_handle_context(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return;
    }
    AcquireSRWLockExclusive(&g_handle_context_lock);
    for (size_t index = 0; index < kHandleContextCapacity; ++index) {
        if (g_handle_contexts[index].handle == reinterpret_cast<uintptr_t>(handle)) {
            g_handle_contexts[index] = HandleContext{};
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_handle_context_lock);
}

void copy_handle_path(HANDLE handle, char* destination, size_t capacity) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    destination[0] = '\0';
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return;
    }
    AcquireSRWLockShared(&g_handle_context_lock);
    for (size_t index = 0; index < kHandleContextCapacity; ++index) {
        if (g_handle_contexts[index].handle == reinterpret_cast<uintptr_t>(handle)) {
            copy_note(destination, capacity, g_handle_contexts[index].path);
            break;
        }
    }
    ReleaseSRWLockShared(&g_handle_context_lock);
}

void observe_api(
    DiagnosticApi api,
    uint64_t begin,
    uint64_t end,
    uintptr_t socket,
    uintptr_t handle,
    uintptr_t overlapped,
    int64_t return_value,
    uint32_t requested_bytes,
    uint32_t completed_bytes,
    uint32_t flags,
    uint32_t control_code,
    uint64_t auxiliary,
    DWORD last_error,
    int wsa_error,
    bool failed,
    bool pending_expected,
    bool allow_incident,
    bool force_record,
    const char* detail,
    bool socket_error,
    int32_t raw_error_override = INT32_MIN) {
    uint64_t now = end;
    int32_t raw_error = raw_error_override != INT32_MIN
        ? raw_error_override
        : (socket_error ? wsa_error : static_cast<int32_t>(last_error));
    bool is_997 = failed && raw_error == ERROR_IO_PENDING;
    bool benign = is_benign_error(raw_error, socket_error);
    uint64_t incident_until = g_incident_until_qpc.load(std::memory_order_acquire);
    bool incident_active = now < incident_until;
    uint64_t duration = elapsed_microseconds(begin, end);
    bool slow = duration >= kSlowCallMilliseconds * 1000ULL;
    bool slow_incident = duration >= kSlowIncidentMilliseconds * 1000ULL;
    bool meaningful_failure = failed && !benign;

    bool incident_started = false;
    uint64_t incident = g_incident_id.load(std::memory_order_acquire);
    if (allow_incident && (is_997 || meaningful_failure || slow_incident)) {
        char reason[128]{};
        if (is_997) {
            copy_note(
                reason,
                sizeof(reason),
                pending_expected ? "997_pending_or_async" : "997_unexpected_sync_or_missing_overlapped");
        } else if (meaningful_failure) {
            copy_note(reason, sizeof(reason), "unexpected_windows_io_error");
        } else {
            copy_note(reason, sizeof(reason), "slow_windows_io_call");
        }
        uint64_t before = g_incident_id.load(std::memory_order_relaxed);
        incident = begin_incident(reason, now);
        incident_started = incident != before;
        incident_active = true;
    }

    bool should_record = force_record || is_997 || meaningful_failure || slow || incident_active;
    if (!should_record || !g_initialized.load(std::memory_order_acquire)) {
        return;
    }

    DiagnosticEvent event{};
    event.kind = DiagnosticEventKind::ApiReturn;
    event.api = api;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    event.incident_id = incident;
    event.qpc_begin = begin;
    event.qpc_end = end;
    event.socket = socket;
    event.handle = handle;
    event.overlapped = overlapped;
    event.return_value = return_value;
    event.raw_error = raw_error;
    event.last_error = last_error;
    event.wsa_error = wsa_error;
    event.requested_bytes = requested_bytes;
    event.completed_bytes = completed_bytes;
    event.flags = flags;
    event.control_code = control_code;
    event.auxiliary = auxiliary;
    char path_note[YUME_DIAGNOSTIC_NOTE_BYTES]{};
    if (handle != 0) {
        copy_handle_path(reinterpret_cast<HANDLE>(handle), path_note, sizeof(path_note));
    }
    if (detail != nullptr && path_note[0] != '\0') {
        _snprintf_s(event.note, sizeof(event.note), _TRUNCATE, "%s path=%s", detail, path_note);
    } else if (detail != nullptr) {
        copy_note(event.note, sizeof(event.note), detail);
    } else if (path_note[0] != '\0') {
        copy_note(event.note, sizeof(event.note), path_note);
    } else if (is_997) {
        copy_note(
            event.note,
            sizeof(event.note),
            pending_expected ? "error_io_pending_expected" : "error_io_pending_unexpected");
    } else if (meaningful_failure) {
        copy_note(event.note, sizeof(event.note), "windows_io_failure");
    } else if (slow) {
        copy_note(event.note, sizeof(event.note), "slow_call");
    } else {
        copy_note(event.note, sizeof(event.note), "incident_window_followup");
    }
    capture_stack(&event);
    enqueue_event(event);

    (void)incident_started;
}

void observe_context_api(
    DiagnosticApi api,
    uint64_t begin,
    uint64_t end,
    int64_t return_value,
    DWORD value) {
    uint64_t until = g_incident_until_qpc.load(std::memory_order_acquire);
    if (end >= until || !g_initialized.load(std::memory_order_acquire)) {
        return;
    }
    DiagnosticEvent event{};
    event.kind = DiagnosticEventKind::ApiReturn;
    event.api = api;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    event.incident_id = g_incident_id.load(std::memory_order_relaxed);
    event.qpc_begin = begin;
    event.qpc_end = end;
    event.return_value = return_value;
    event.raw_error = static_cast<int32_t>(value);
    event.last_error = value;
    event.wsa_error = 0;
    copy_note(event.note, sizeof(event.note), "application_error_retrieval_after_incident");
    capture_stack(&event);
    enqueue_event(event);
}

bool enter_hook() {
    if (g_inside_hook) {
        return false;
    }
    g_inside_hook = true;
    return true;
}

void leave_hook(DWORD saved_last_error, int saved_wsa_error) {
    if (g_real.wsa_set_last_error != nullptr) {
        g_real.wsa_set_last_error(saved_wsa_error);
    } else {
        WSASetLastError(saved_wsa_error);
    }
    if (g_real.set_last_error != nullptr) {
        g_real.set_last_error(saved_last_error);
    } else {
        SetLastError(saved_last_error);
    }
    g_inside_hook = false;
}

DWORD current_last_error() {
    return g_real.get_last_error != nullptr ? g_real.get_last_error() : GetLastError();
}

int current_wsa_error() {
    return g_real.wsa_get_last_error != nullptr ? g_real.wsa_get_last_error() : WSAGetLastError();
}

DWORD safe_read_dword(LPDWORD value) {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

LPOVERLAPPED safe_read_overlapped(LPOVERLAPPED* value) {
    if (value == nullptr) {
        return nullptr;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

ULONG_PTR safe_read_ulong_ptr(PULONG_PTR value) {
    if (value == nullptr) {
        return 0;
    }
    __try {
        return *value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint32_t requested_from_wsabufs(LPWSABUF buffers, DWORD count) {
    if (buffers == nullptr) {
        return 0;
    }
    uint64_t total = 0;
    __try {
        DWORD bounded_count = count > 64 ? 64 : count;
        for (DWORD index = 0; index < bounded_count; ++index) {
            total += buffers[index].len;
            if (total >= UINT32_MAX) {
                return UINT32_MAX;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return static_cast<uint32_t>(total);
}

void make_completion_detail(char* destination, size_t capacity, const CompletionInfo& info, uint64_t end) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    if (!info.found) {
        copy_note(destination, capacity, "completion_without_observed_submit");
        return;
    }
    uint64_t age = elapsed_microseconds(info.submitted_qpc, end);
    _snprintf_s(
        destination,
        capacity,
        _TRUNCATE,
        "completion_for=%s age_us=%llu",
        api_name(info.submit_api),
        static_cast<unsigned long long>(age));
}

void make_native_completion_detail(
    char* destination,
    size_t capacity,
    const CompletionInfo& info,
    const NativeIoStatus& io_status,
    uint64_t end) {
    if (destination == nullptr || capacity == 0) {
        return;
    }
    if (!info.found) {
        copy_note(destination, capacity, "wait_without_observed_nt_submit");
        return;
    }
    uint64_t age = elapsed_microseconds(info.submitted_qpc, end);
    if (!io_status.valid) {
        _snprintf_s(
            destination,
            capacity,
            _TRUNCATE,
            "nt_completion_for=%s age_us=%llu io_status=unreadable",
            api_name(info.submit_api),
            static_cast<unsigned long long>(age));
        return;
    }
    _snprintf_s(
        destination,
        capacity,
        _TRUNCATE,
        "nt_completion_for=%s age_us=%llu io_status=0x%08lx information=%llu",
        api_name(info.submit_api),
        static_cast<unsigned long long>(age),
        static_cast<unsigned long>(static_cast<uint32_t>(io_status.status)),
        static_cast<unsigned long long>(io_status.information));
}

DWORD WINAPI hook_get_last_error() {
    if (g_real.get_last_error == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }
    if (!enter_hook()) {
        return g_real.get_last_error();
    }
    DWORD value = g_real.get_last_error();
    if (g_incident_end_emitted.load(std::memory_order_acquire) ||
        !g_initialized.load(std::memory_order_acquire)) {
        g_inside_hook = false;
        return value;
    }
    uint64_t begin = qpc_now();
    uint64_t end = qpc_now();
    observe_context_api(DiagnosticApi::GetLastError, begin, end, value, value);
    leave_hook(value, current_wsa_error());
    return value;
}

int WSAAPI hook_wsa_get_last_error() {
    if (g_real.wsa_get_last_error == nullptr) {
        return WSAEOPNOTSUPP;
    }
    if (!enter_hook()) {
        return g_real.wsa_get_last_error();
    }
    int value = g_real.wsa_get_last_error();
    if (g_incident_end_emitted.load(std::memory_order_acquire) ||
        !g_initialized.load(std::memory_order_acquire)) {
        g_inside_hook = false;
        return value;
    }
    uint64_t begin = qpc_now();
    DWORD saved_last_error = current_last_error();
    uint64_t end = qpc_now();
    observe_context_api(DiagnosticApi::WsaGetLastError, begin, end, value, static_cast<DWORD>(value));
    leave_hook(saved_last_error, value);
    return value;
}

int WSAAPI hook_recv(SOCKET socket, char* buffer, int length, int flags) {
    if (g_real.recv == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.recv(socket, buffer, length, flags);
    }
    uint64_t begin = qpc_now();
    int result = g_real.recv(socket, buffer, length, flags);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_api(
        DiagnosticApi::Recv,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        0,
        result,
        length > 0 ? static_cast<uint32_t>(length) : 0,
        result > 0 ? static_cast<uint32_t>(result) : 0,
        static_cast<uint32_t>(flags),
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        false,
        true,
        false,
        nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_send(SOCKET socket, const char* buffer, int length, int flags) {
    if (g_real.send == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.send(socket, buffer, length, flags);
    }
    uint64_t begin = qpc_now();
    int result = g_real.send(socket, buffer, length, flags);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_api(
        DiagnosticApi::Send,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        0,
        result,
        length > 0 ? static_cast<uint32_t>(length) : 0,
        result > 0 ? static_cast<uint32_t>(result) : 0,
        static_cast<uint32_t>(flags),
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        false,
        true,
        false,
        nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_wsa_recv(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD received,
    LPDWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) {
    if (g_real.wsa_recv == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.wsa_recv(
            socket, buffers, buffer_count, received, flags, overlapped, completion_routine);
    }
    uint64_t begin = qpc_now();
    int result = g_real.wsa_recv(
        socket, buffers, buffer_count, received, flags, overlapped, completion_routine);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    uint32_t requested = requested_from_wsabufs(buffers, buffer_count);
    uint32_t completed = safe_read_dword(received);
    uint32_t output_flags = safe_read_dword(flags);
    bool pending = result == SOCKET_ERROR && saved_wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            static_cast<uintptr_t>(socket),
            DiagnosticApi::WsaRecv,
            begin,
            requested);
    }
    char detail[128]{};
    if (pending) {
        copy_note(detail, sizeof(detail), "overlapped_submit_pending");
    }
    observe_api(
        DiagnosticApi::WsaRecv,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        completed,
        output_flags,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        overlapped != nullptr,
        true,
        false,
        detail[0] == '\0' ? nullptr : detail,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_wsa_send(
    SOCKET socket,
    LPWSABUF buffers,
    DWORD buffer_count,
    LPDWORD sent,
    DWORD flags,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) {
    if (g_real.wsa_send == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.wsa_send(
            socket, buffers, buffer_count, sent, flags, overlapped, completion_routine);
    }
    uint64_t begin = qpc_now();
    int result = g_real.wsa_send(
        socket, buffers, buffer_count, sent, flags, overlapped, completion_routine);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    uint32_t requested = requested_from_wsabufs(buffers, buffer_count);
    uint32_t completed = safe_read_dword(sent);
    bool pending = result == SOCKET_ERROR && saved_wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            static_cast<uintptr_t>(socket),
            DiagnosticApi::WsaSend,
            begin,
            requested);
    }
    char detail[128]{};
    if (pending) {
        copy_note(detail, sizeof(detail), "overlapped_submit_pending");
    }
    observe_api(
        DiagnosticApi::WsaSend,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        completed,
        flags,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        overlapped != nullptr,
        true,
        false,
        detail[0] == '\0' ? nullptr : detail,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WSAAPI hook_wsa_get_overlapped_result(
    SOCKET socket,
    LPWSAOVERLAPPED overlapped,
    LPDWORD transferred,
    BOOL wait,
    LPDWORD flags) {
    if (g_real.wsa_get_overlapped_result == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.wsa_get_overlapped_result(socket, overlapped, transferred, wait, flags);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.wsa_get_overlapped_result(socket, overlapped, transferred, wait, flags);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool completed = result != FALSE ||
        (saved_wsa_error != WSA_IO_INCOMPLETE && saved_wsa_error != WSA_IO_PENDING);
    CompletionInfo info = completed ? pending_remove(reinterpret_cast<uintptr_t>(overlapped)) : CompletionInfo{};
    char detail[128]{};
    make_completion_detail(detail, sizeof(detail), info, end);
    observe_api(
        DiagnosticApi::WsaGetOverlappedResult,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        info.requested_bytes,
        safe_read_dword(transferred),
        safe_read_dword(flags),
        0,
        info.found ? elapsed_microseconds(info.submitted_qpc, end) : 0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        !completed,
        true,
        info.found,
        detail,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_get_overlapped_result(
    HANDLE handle,
    LPOVERLAPPED overlapped,
    LPDWORD transferred,
    BOOL wait) {
    if (g_real.get_overlapped_result == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.get_overlapped_result(handle, overlapped, transferred, wait);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.get_overlapped_result(handle, overlapped, transferred, wait);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool completed = result != FALSE ||
        (saved_last_error != ERROR_IO_INCOMPLETE && saved_last_error != ERROR_IO_PENDING);
    CompletionInfo info = completed ? pending_remove(reinterpret_cast<uintptr_t>(overlapped)) : CompletionInfo{};
    char detail[128]{};
    make_completion_detail(detail, sizeof(detail), info, end);
    observe_api(
        DiagnosticApi::GetOverlappedResult,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        info.requested_bytes,
        safe_read_dword(transferred),
        wait != FALSE ? 1U : 0U,
        0,
        info.found ? elapsed_microseconds(info.submitted_qpc, end) : 0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        !completed,
        true,
        info.found,
        detail,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_get_queued_completion_status(
    HANDLE port,
    LPDWORD transferred,
    PULONG_PTR completion_key,
    LPOVERLAPPED* overlapped,
    DWORD milliseconds) {
    if (g_real.get_queued_completion_status == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.get_queued_completion_status(
            port, transferred, completion_key, overlapped, milliseconds);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.get_queued_completion_status(
        port, transferred, completion_key, overlapped, milliseconds);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    LPOVERLAPPED completed_overlapped = safe_read_overlapped(overlapped);
    CompletionInfo info = completed_overlapped == nullptr
        ? CompletionInfo{}
        : pending_remove(reinterpret_cast<uintptr_t>(completed_overlapped));
    char detail[160]{};
    make_completion_detail(detail, sizeof(detail), info, end);
    observe_api(
        DiagnosticApi::GetQueuedCompletionStatus,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(port),
        reinterpret_cast<uintptr_t>(completed_overlapped),
        result,
        info.requested_bytes,
        safe_read_dword(transferred),
        milliseconds,
        0,
        static_cast<uint64_t>(safe_read_ulong_ptr(completion_key)),
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        false,
        true,
        completed_overlapped != nullptr,
        detail,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_get_queued_completion_status_ex(
    HANDLE port,
    LPOVERLAPPED_ENTRY entries,
    ULONG entry_capacity,
    PULONG removed,
    DWORD milliseconds,
    BOOL alertable) {
    if (g_real.get_queued_completion_status_ex == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.get_queued_completion_status_ex(
            port, entries, entry_capacity, removed, milliseconds, alertable);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.get_queued_completion_status_ex(
        port, entries, entry_capacity, removed, milliseconds, alertable);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();

    ULONG count = result == FALSE ? 0 : safe_read_dword(reinterpret_cast<LPDWORD>(removed));
    if (count > entry_capacity) {
        count = entry_capacity;
    }
    uint64_t maximum_age = 0;
    uint64_t requested_total = 0;
    uint64_t completed_total = 0;
    uint32_t tracked = 0;
    uintptr_t first_overlapped = 0;
    uint64_t first_completion_key = 0;
    for (ULONG index = 0; index < count && entries != nullptr; ++index) {
        if (index == 0) {
            first_overlapped = reinterpret_cast<uintptr_t>(entries[index].lpOverlapped);
            first_completion_key = static_cast<uint64_t>(entries[index].lpCompletionKey);
        }
        completed_total += entries[index].dwNumberOfBytesTransferred;
        CompletionInfo info = pending_remove(reinterpret_cast<uintptr_t>(entries[index].lpOverlapped));
        if (info.found) {
            ++tracked;
            requested_total += info.requested_bytes;
            uint64_t age = elapsed_microseconds(info.submitted_qpc, end);
            if (age > maximum_age) {
                maximum_age = age;
            }
        }
    }
    char detail[160]{};
    _snprintf_s(
        detail,
        sizeof(detail),
        _TRUNCATE,
        "completion_count=%lu tracked=%u max_age_us=%llu",
        count,
        tracked,
        static_cast<unsigned long long>(maximum_age));
    observe_api(
        DiagnosticApi::GetQueuedCompletionStatusEx,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(port),
        first_overlapped,
        result,
        requested_total > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(requested_total),
        completed_total > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(completed_total),
        milliseconds,
        count,
        first_completion_key,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        false,
        true,
        count != 0,
        detail,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_connect(SOCKET socket, const sockaddr* address, int address_length) {
    if (g_real.connect == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.connect(socket, address, address_length);
    }
    uint64_t begin = qpc_now();
    int result = g_real.connect(socket, address, address_length);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_api(
        DiagnosticApi::Connect,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        0,
        result,
        address_length > 0 ? static_cast<uint32_t>(address_length) : 0,
        0,
        0,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        false,
        true,
        false,
        nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_shutdown(SOCKET socket, int how) {
    if (g_real.shutdown == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.shutdown(socket, how);
    }
    uint64_t begin = qpc_now();
    int result = g_real.shutdown(socket, how);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_api(
        DiagnosticApi::Shutdown,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        0,
        result,
        0,
        0,
        static_cast<uint32_t>(how),
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        false,
        true,
        false,
        nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_closesocket(SOCKET socket) {
    if (g_real.close_socket == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.close_socket(socket);
    }
    uint64_t begin = qpc_now();
    int result = g_real.close_socket(socket);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_api(
        DiagnosticApi::CloseSocket,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        0,
        result,
        0,
        0,
        0,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        false,
        true,
        false,
        nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

int WSAAPI hook_wsa_ioctl(
    SOCKET socket,
    DWORD control_code,
    LPVOID input,
    DWORD input_size,
    LPVOID output,
    DWORD output_size,
    LPDWORD returned,
    LPWSAOVERLAPPED overlapped,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE completion_routine) {
    if (g_real.wsa_ioctl == nullptr) {
        WSASetLastError(WSANOTINITIALISED);
        return SOCKET_ERROR;
    }
    if (!enter_hook()) {
        return g_real.wsa_ioctl(
            socket,
            control_code,
            input,
            input_size,
            output,
            output_size,
            returned,
            overlapped,
            completion_routine);
    }
    uint64_t begin = qpc_now();
    int result = g_real.wsa_ioctl(
        socket,
        control_code,
        input,
        input_size,
        output,
        output_size,
        returned,
        overlapped,
        completion_routine);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool pending = result == SOCKET_ERROR && saved_wsa_error == WSA_IO_PENDING && overlapped != nullptr;
    uint64_t combined_size = static_cast<uint64_t>(input_size) + output_size;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            static_cast<uintptr_t>(socket),
            DiagnosticApi::WsaIoctl,
            begin,
            combined_size > UINT32_MAX
                ? UINT32_MAX
                : static_cast<uint32_t>(combined_size));
    }
    observe_api(
        DiagnosticApi::WsaIoctl,
        begin,
        end,
        static_cast<uintptr_t>(socket),
        0,
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        input_size,
        safe_read_dword(returned),
        output_size,
        control_code,
        0,
        saved_last_error,
        saved_wsa_error,
        result == SOCKET_ERROR,
        overlapped != nullptr,
        true,
        false,
        pending ? "overlapped_submit_pending" : nullptr,
        true);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_read_file(
    HANDLE handle,
    LPVOID buffer,
    DWORD requested,
    LPDWORD transferred,
    LPOVERLAPPED overlapped) {
    if (g_real.read_file == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.read_file(handle, buffer, requested, transferred, overlapped);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.read_file(handle, buffer, requested, transferred, overlapped);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool pending = result == FALSE && saved_last_error == ERROR_IO_PENDING && overlapped != nullptr;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            DiagnosticApi::ReadFile,
            begin,
            requested);
    }
    observe_api(
        DiagnosticApi::ReadFile,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        safe_read_dword(transferred),
        0,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        overlapped != nullptr,
        true,
        false,
        pending ? "overlapped_submit_pending" : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_write_file(
    HANDLE handle,
    LPCVOID buffer,
    DWORD requested,
    LPDWORD transferred,
    LPOVERLAPPED overlapped) {
    if (g_real.write_file == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.write_file(handle, buffer, requested, transferred, overlapped);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.write_file(handle, buffer, requested, transferred, overlapped);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool pending = result == FALSE && saved_last_error == ERROR_IO_PENDING && overlapped != nullptr;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            DiagnosticApi::WriteFile,
            begin,
            requested);
    }
    observe_api(
        DiagnosticApi::WriteFile,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        safe_read_dword(transferred),
        0,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        overlapped != nullptr,
        true,
        false,
        pending ? "overlapped_submit_pending" : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_read_file_ex(
    HANDLE handle,
    LPVOID buffer,
    DWORD requested,
    LPOVERLAPPED overlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE completion_routine) {
    if (g_real.read_file_ex == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.read_file_ex(handle, buffer, requested, overlapped, completion_routine);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.read_file_ex(handle, buffer, requested, overlapped, completion_routine);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    if (result != FALSE && overlapped != nullptr) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            DiagnosticApi::ReadFileEx,
            begin,
            requested);
    }
    observe_api(
        DiagnosticApi::ReadFileEx,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        0,
        completion_routine == nullptr ? 0U : 1U,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        overlapped != nullptr,
        true,
        false,
        result != FALSE ? "overlapped_submit_accepted" : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_write_file_ex(
    HANDLE handle,
    LPCVOID buffer,
    DWORD requested,
    LPOVERLAPPED overlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE completion_routine) {
    if (g_real.write_file_ex == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.write_file_ex(handle, buffer, requested, overlapped, completion_routine);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.write_file_ex(handle, buffer, requested, overlapped, completion_routine);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    if (result != FALSE && overlapped != nullptr) {
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            DiagnosticApi::WriteFileEx,
            begin,
            requested);
    }
    observe_api(
        DiagnosticApi::WriteFileEx,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        requested,
        0,
        completion_routine == nullptr ? 0U : 1U,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        overlapped != nullptr,
        true,
        false,
        result != FALSE ? "overlapped_submit_accepted" : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_device_io_control(
    HANDLE handle,
    DWORD control_code,
    LPVOID input,
    DWORD input_size,
    LPVOID output,
    DWORD output_size,
    LPDWORD returned,
    LPOVERLAPPED overlapped) {
    if (g_real.device_io_control == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.device_io_control(
            handle,
            control_code,
            input,
            input_size,
            output,
            output_size,
            returned,
            overlapped);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.device_io_control(
        handle,
        control_code,
        input,
        input_size,
        output,
        output_size,
        returned,
        overlapped);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool pending = result == FALSE && saved_last_error == ERROR_IO_PENDING && overlapped != nullptr;
    if (pending) {
        uint64_t combined = static_cast<uint64_t>(input_size) + output_size;
        pending_add(
            reinterpret_cast<uintptr_t>(overlapped),
            reinterpret_cast<uintptr_t>(handle),
            DiagnosticApi::DeviceIoControl,
            begin,
            combined > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(combined));
    }
    observe_api(
        DiagnosticApi::DeviceIoControl,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        input_size,
        safe_read_dword(returned),
        output_size,
        control_code,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        overlapped != nullptr,
        true,
        false,
        pending ? "overlapped_submit_pending" : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_cancel_io_ex(HANDLE handle, LPOVERLAPPED overlapped) {
    if (g_real.cancel_io_ex == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.cancel_io_ex(handle, overlapped);
    }
    uint64_t begin = qpc_now();
    BOOL result = g_real.cancel_io_ex(handle, overlapped);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    CompletionInfo info = result != FALSE && overlapped != nullptr
        ? pending_lookup(reinterpret_cast<uintptr_t>(overlapped))
        : CompletionInfo{};
    observe_api(
        DiagnosticApi::CancelIoEx,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(overlapped),
        result,
        info.requested_bytes,
        0,
        0,
        0,
        info.found ? elapsed_microseconds(info.submitted_qpc, end) : 0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        false,
        true,
        result != FALSE,
        result != FALSE
            ? "overlapped_cancel_requested_completion_still_required"
            : nullptr,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

HANDLE WINAPI hook_create_file_w(
    LPCWSTR path,
    DWORD desired_access,
    DWORD share_mode,
    LPSECURITY_ATTRIBUTES security_attributes,
    DWORD creation_disposition,
    DWORD flags_and_attributes,
    HANDLE template_file) {
    if (g_real.create_file_w == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (!enter_hook()) {
        return g_real.create_file_w(
            path,
            desired_access,
            share_mode,
            security_attributes,
            creation_disposition,
            flags_and_attributes,
            template_file);
    }
    uint64_t begin = qpc_now();
    HANDLE result = g_real.create_file_w(
        path,
        desired_access,
        share_mode,
        security_attributes,
        creation_disposition,
        flags_and_attributes,
        template_file);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    if (result != INVALID_HANDLE_VALUE) {
        set_handle_context(result, path);
    }
    char detail[YUME_DIAGNOSTIC_NOTE_BYTES]{};
    if (path != nullptr) {
        std::string utf8 = utf8_from_wide(path);
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "path=%s", utf8.c_str());
    }
    observe_api(
        DiagnosticApi::CreateFileW,
        begin,
        end,
        0,
        result == INVALID_HANDLE_VALUE ? 0 : reinterpret_cast<uintptr_t>(result),
        0,
        reinterpret_cast<intptr_t>(result),
        0,
        0,
        flags_and_attributes,
        creation_disposition,
        desired_access,
        saved_last_error,
        saved_wsa_error,
        result == INVALID_HANDLE_VALUE,
        false,
        false,
        false,
        detail[0] == '\0' ? nullptr : detail,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

BOOL WINAPI hook_close_handle(HANDLE handle) {
    if (g_real.close_handle == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (!enter_hook()) {
        return g_real.close_handle(handle);
    }
    char detail[YUME_DIAGNOSTIC_NOTE_BYTES]{};
    copy_handle_path(handle, detail, sizeof(detail));
    uint64_t begin = qpc_now();
    BOOL result = g_real.close_handle(handle);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    if (result != FALSE) {
        clear_handle_context(handle);
    }
    observe_api(
        DiagnosticApi::CloseHandle,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        0,
        result,
        0,
        0,
        0,
        0,
        0,
        saved_last_error,
        saved_wsa_error,
        result == FALSE,
        false,
        false,
        false,
        detail[0] == '\0' ? nullptr : detail,
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

constexpr NTSTATUS kStatusPending = static_cast<NTSTATUS>(0x00000103L);
constexpr NTSTATUS kStatusNotImplemented = static_cast<NTSTATUS>(0xC0000002L);

void observe_nt_open(
    DiagnosticApi api,
    uint64_t begin,
    uint64_t end,
    PHANDLE file_handle,
    POBJECT_ATTRIBUTES object_attributes,
    NTSTATUS status,
    ACCESS_MASK desired_access,
    ULONG share_access,
    ULONG options,
    DWORD saved_last_error,
    int saved_wsa_error) {
    HANDLE result_handle = safe_read_handle(file_handle);
    std::string path = object_path_from_attributes(object_attributes);
    if (status >= 0 && status != kStatusPending && result_handle != nullptr &&
        result_handle != INVALID_HANDLE_VALUE && !path.empty()) {
        set_handle_context_utf8(result_handle, path.c_str());
    }
    char detail[YUME_DIAGNOSTIC_NOTE_BYTES]{};
    if (!path.empty()) {
        _snprintf_s(detail, sizeof(detail), _TRUNCATE, "nt_path=%s", path.c_str());
    }
    observe_api(
        api,
        begin,
        end,
        0,
        result_handle == nullptr || result_handle == INVALID_HANDLE_VALUE
            ? 0
            : reinterpret_cast<uintptr_t>(result_handle),
        0,
        status,
        0,
        0,
        share_access,
        options,
        static_cast<uint64_t>(desired_access),
        saved_last_error,
        saved_wsa_error,
        status < 0,
        status == kStatusPending,
        false,
        status == kStatusPending,
        detail[0] == '\0' ? nullptr : detail,
        false,
        static_cast<int32_t>(status));
}

NTSTATUS NTAPI hook_nt_create_file(
    PHANDLE file_handle,
    ACCESS_MASK desired_access,
    POBJECT_ATTRIBUTES object_attributes,
    PIO_STATUS_BLOCK io_status_block,
    PLARGE_INTEGER allocation_size,
    ULONG file_attributes,
    ULONG share_access,
    ULONG create_disposition,
    ULONG create_options,
    PVOID ea_buffer,
    ULONG ea_length) {
    if (g_real.nt_create_file == nullptr) {
        return kStatusNotImplemented;
    }
    if (!enter_hook()) {
        return g_real.nt_create_file(
            file_handle,
            desired_access,
            object_attributes,
            io_status_block,
            allocation_size,
            file_attributes,
            share_access,
            create_disposition,
            create_options,
            ea_buffer,
            ea_length);
    }
    uint64_t begin = qpc_now();
    NTSTATUS status = g_real.nt_create_file(
        file_handle,
        desired_access,
        object_attributes,
        io_status_block,
        allocation_size,
        file_attributes,
        share_access,
        create_disposition,
        create_options,
        ea_buffer,
        ea_length);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_nt_open(
        DiagnosticApi::NtCreateFile,
        begin,
        end,
        file_handle,
        object_attributes,
        status,
        desired_access,
        share_access,
        create_options,
        saved_last_error,
        saved_wsa_error);
    leave_hook(saved_last_error, saved_wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_open_file(
    PHANDLE file_handle,
    ACCESS_MASK desired_access,
    POBJECT_ATTRIBUTES object_attributes,
    PIO_STATUS_BLOCK io_status_block,
    ULONG share_access,
    ULONG open_options) {
    if (g_real.nt_open_file == nullptr) {
        return kStatusNotImplemented;
    }
    if (!enter_hook()) {
        return g_real.nt_open_file(
            file_handle,
            desired_access,
            object_attributes,
            io_status_block,
            share_access,
            open_options);
    }
    uint64_t begin = qpc_now();
    NTSTATUS status = g_real.nt_open_file(
        file_handle,
        desired_access,
        object_attributes,
        io_status_block,
        share_access,
        open_options);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_nt_open(
        DiagnosticApi::NtOpenFile,
        begin,
        end,
        file_handle,
        object_attributes,
        status,
        desired_access,
        share_access,
        open_options,
        saved_last_error,
        saved_wsa_error);
    leave_hook(saved_last_error, saved_wsa_error);
    return status;
}

void observe_nt_submission(
    DiagnosticApi api,
    uint64_t begin,
    uint64_t end,
    HANDLE handle,
    PVOID io_status_block,
    NTSTATUS status,
    uint32_t requested,
    uint32_t control_code,
    const char* pending_note,
    HANDLE completion_event,
    DWORD saved_last_error,
    int saved_wsa_error) {
    bool pending = status == kStatusPending;
    if (pending) {
        pending_add(
            reinterpret_cast<uintptr_t>(io_status_block),
            reinterpret_cast<uintptr_t>(handle),
            api,
            begin,
            requested,
            reinterpret_cast<uintptr_t>(
                completion_event == nullptr ? handle : completion_event),
            true);
    }
    observe_api(
        api,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        reinterpret_cast<uintptr_t>(io_status_block),
        status,
        requested,
        0,
        0,
        control_code,
        static_cast<uint32_t>(status),
        saved_last_error,
        saved_wsa_error,
        status < 0,
        pending,
        false,
        false,
        pending ? pending_note : nullptr,
        false,
        static_cast<int32_t>(status));
}

NTSTATUS NTAPI hook_nt_read_file(
    HANDLE handle,
    HANDLE event,
    PVOID apc_routine,
    PVOID apc_context,
    PVOID io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) {
    if (g_real.nt_read_file == nullptr) {
        return kStatusNotImplemented;
    }
    if (!enter_hook()) {
        return g_real.nt_read_file(
            handle,
            event,
            apc_routine,
            apc_context,
            io_status_block,
            buffer,
            length,
            byte_offset,
            key);
    }
    uint64_t begin = qpc_now();
    NTSTATUS status = g_real.nt_read_file(
        handle,
        event,
        apc_routine,
        apc_context,
        io_status_block,
        buffer,
        length,
        byte_offset,
        key);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_nt_submission(
        DiagnosticApi::NtReadFile,
        begin,
        end,
        handle,
        io_status_block,
        status,
        length,
        0,
        "ntstatus_pending_file_read",
        event,
        saved_last_error,
        saved_wsa_error);
    leave_hook(saved_last_error, saved_wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_write_file(
    HANDLE handle,
    HANDLE event,
    PVOID apc_routine,
    PVOID apc_context,
    PVOID io_status_block,
    PVOID buffer,
    ULONG length,
    PLARGE_INTEGER byte_offset,
    PULONG key) {
    if (g_real.nt_write_file == nullptr) {
        return kStatusNotImplemented;
    }
    if (!enter_hook()) {
        return g_real.nt_write_file(
            handle,
            event,
            apc_routine,
            apc_context,
            io_status_block,
            buffer,
            length,
            byte_offset,
            key);
    }
    uint64_t begin = qpc_now();
    NTSTATUS status = g_real.nt_write_file(
        handle,
        event,
        apc_routine,
        apc_context,
        io_status_block,
        buffer,
        length,
        byte_offset,
        key);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    observe_nt_submission(
        DiagnosticApi::NtWriteFile,
        begin,
        end,
        handle,
        io_status_block,
        status,
        length,
        0,
        "ntstatus_pending_file_write",
        event,
        saved_last_error,
        saved_wsa_error);
    leave_hook(saved_last_error, saved_wsa_error);
    return status;
}

NTSTATUS NTAPI hook_nt_device_io_control_file(
    HANDLE handle,
    HANDLE event,
    PVOID apc_routine,
    PVOID apc_context,
    PVOID io_status_block,
    ULONG control_code,
    PVOID input,
    ULONG input_length,
    PVOID output,
    ULONG output_length) {
    if (g_real.nt_device_io_control_file == nullptr) {
        return kStatusNotImplemented;
    }
    if (!enter_hook()) {
        return g_real.nt_device_io_control_file(
            handle,
            event,
            apc_routine,
            apc_context,
            io_status_block,
            control_code,
            input,
            input_length,
            output,
            output_length);
    }
    uint64_t begin = qpc_now();
    NTSTATUS status = g_real.nt_device_io_control_file(
        handle,
        event,
        apc_routine,
        apc_context,
        io_status_block,
        control_code,
        input,
        input_length,
        output,
        output_length);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    uint64_t combined = static_cast<uint64_t>(input_length) + output_length;
    observe_nt_submission(
        DiagnosticApi::NtDeviceIoControlFile,
        begin,
        end,
        handle,
        io_status_block,
        status,
        combined > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(combined),
        control_code,
        "ntstatus_pending_device_control",
        event,
        saved_last_error,
        saved_wsa_error);
    leave_hook(saved_last_error, saved_wsa_error);
    return status;
}

ULONG NTAPI hook_rtl_nt_status_to_dos_error(NTSTATUS status) {
    if (g_real.rtl_nt_status_to_dos_error == nullptr) {
        return ERROR_MR_MID_NOT_FOUND;
    }
    if (!enter_hook()) {
        return g_real.rtl_nt_status_to_dos_error(status);
    }
    uint64_t begin = qpc_now();
    ULONG result = g_real.rtl_nt_status_to_dos_error(status);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    bool mapped_pending = result == ERROR_IO_PENDING || status == kStatusPending;
    if (mapped_pending) {
        begin_incident("ntstatus_mapped_to_997", end);
    }
    observe_api(
        DiagnosticApi::RtlNtStatusToDosError,
        begin,
        end,
        0,
        0,
        0,
        result,
        0,
        0,
        0,
        0,
        static_cast<uint32_t>(status),
        saved_last_error,
        saved_wsa_error,
        mapped_pending,
        false,
        false,
        mapped_pending,
        mapped_pending ? "ntstatus_to_error_997" : "ntstatus_to_dos_error",
        false,
        static_cast<int32_t>(result));
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

DWORD WINAPI hook_wait_for_single_object(HANDLE handle, DWORD milliseconds) {
    if (g_real.wait_for_single_object == nullptr) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return WAIT_FAILED;
    }
    if (!enter_hook()) {
        return g_real.wait_for_single_object(handle, milliseconds);
    }
    uint64_t begin = qpc_now();
    DWORD result = g_real.wait_for_single_object(handle, milliseconds);
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    uint64_t end = qpc_now();
    CompletionInfo completion = result == WAIT_OBJECT_0 &&
            g_wait_pending_count.load(std::memory_order_acquire) != 0
        ? pending_remove_for_wait_object(
              reinterpret_cast<uintptr_t>(handle),
              GetCurrentThreadId())
        : CompletionInfo{};
    NativeIoStatus io_status = completion.found
        ? safe_read_native_io_status(reinterpret_cast<PVOID>(completion.key))
        : NativeIoStatus{};
    char detail[YUME_DIAGNOSTIC_NOTE_BYTES]{};
    if (completion.found) {
        make_native_completion_detail(detail, sizeof(detail), completion, io_status, end);
    }
    uint64_t completed = io_status.valid ? io_status.information : 0;
    observe_api(
        DiagnosticApi::WaitForSingleObject,
        begin,
        end,
        0,
        reinterpret_cast<uintptr_t>(handle),
        completion.key,
        result,
        completion.found ? completion.requested_bytes : milliseconds,
        completed > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(completed),
        milliseconds,
        io_status.valid ? static_cast<uint32_t>(io_status.status) : 0,
        completion.found
            ? elapsed_microseconds(completion.submitted_qpc, end)
            : 0,
        saved_last_error,
        saved_wsa_error,
        result == WAIT_FAILED || (io_status.valid && io_status.status < 0),
        false,
        false,
        false,
        completion.found ? detail : "application_wait_after_io",
        false);
    leave_hook(saved_last_error, saved_wsa_error);
    return result;
}

void flush_before_target_exit(uint32_t exit_code, const char* source) {
    char detail[96]{};
    _snprintf_s(
        detail,
        sizeof(detail),
        _TRUNCATE,
        "target_exit source=%s code=%u",
        source,
        exit_code);
    make_runtime_event(detail);
    end_active_incident("target_exit_before_incident_window_complete");
    g_stop.store(true, std::memory_order_release);
    if (g_stop_event != nullptr) {
        SetEvent(g_stop_event);
    }
    if (g_log_wake != nullptr) {
        SetEvent(g_log_wake);
    }
    if (g_logger_thread != nullptr && GetThreadId(g_logger_thread) != GetCurrentThreadId()) {
        if (g_real.wait_for_single_object != nullptr) {
            g_real.wait_for_single_object(g_logger_thread, 5000);
        } else {
            WaitForSingleObject(g_logger_thread, 5000);
        }
    }
}

VOID WINAPI hook_exit_process(UINT exit_code) {
    if (g_real.exit_process == nullptr) {
        TerminateProcess(GetCurrentProcess(), exit_code);
        return;
    }
    if (!enter_hook()) {
        g_real.exit_process(exit_code);
        return;
    }

    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    flush_before_target_exit(exit_code, "ExitProcess");
    leave_hook(saved_last_error, saved_wsa_error);
    g_real.exit_process(exit_code);
}

void __cdecl hook_crt_exit(int exit_code) {
    if (g_real.crt_exit == nullptr) {
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
        return;
    }
    if (!enter_hook()) {
        g_real.crt_exit(exit_code);
        return;
    }
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    flush_before_target_exit(static_cast<uint32_t>(exit_code), "crt_exit");
    leave_hook(saved_last_error, saved_wsa_error);
    g_real.crt_exit(exit_code);
}

void __cdecl hook_crt_immediate_exit(int exit_code) {
    if (g_real.crt_immediate_exit == nullptr) {
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
        return;
    }
    if (!enter_hook()) {
        g_real.crt_immediate_exit(exit_code);
        return;
    }
    DWORD saved_last_error = current_last_error();
    int saved_wsa_error = current_wsa_error();
    flush_before_target_exit(static_cast<uint32_t>(exit_code), "crt_immediate_exit");
    leave_hook(saved_last_error, saved_wsa_error);
    g_real.crt_immediate_exit(exit_code);
}

void maybe_emit_incident_end(std::ofstream& log) {
    uint64_t until = g_incident_until_qpc.load(std::memory_order_acquire);
    uint64_t now = qpc_now();
    if (until == 0 || now < until || g_incident_end_emitted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    DiagnosticEvent event{};
    event.kind = DiagnosticEventKind::IncidentEnd;
    event.api = DiagnosticApi::None;
    event.process_id = GetCurrentProcessId();
    event.thread_id = GetCurrentThreadId();
    event.incident_id = g_incident_id.load(std::memory_order_relaxed);
    event.qpc_begin = until;
    event.qpc_end = now;
    copy_note(event.note, sizeof(event.note), "post_incident_window_complete");
    // This event is emitted directly by the consumer so it cannot be delayed behind a full ring.
    // The normal formatter is defined below.
    (void)log;
    enqueue_event(event);
}

std::string escaped_note(const char* note) {
    std::string result;
    if (note == nullptr) {
        return result;
    }
    for (const char* cursor = note; *cursor != '\0'; ++cursor) {
        if (*cursor == '\\' || *cursor == '"') {
            result.push_back('\\');
            result.push_back(*cursor);
        } else if (*cursor == '\r' || *cursor == '\n' || *cursor == '\t') {
            result.push_back(' ');
        } else {
            result.push_back(*cursor);
        }
    }
    return result;
}

std::string format_stack(const DiagnosticEvent& event) {
    std::ostringstream output;
    output << '[';
    HANDLE process = GetCurrentProcess();
    for (uint32_t index = 0; index < event.stack_count; ++index) {
        if (index != 0) {
            output << ';';
        }
        DWORD64 address = reinterpret_cast<DWORD64>(event.stack[index]);
        char symbol_buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
        PSYMBOL_INFO symbol = reinterpret_cast<PSYMBOL_INFO>(symbol_buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        DWORD64 displacement = 0;
        if (SymFromAddr(process, address, &displacement, symbol) != FALSE) {
            output << symbol->Name << "+0x" << std::hex << displacement << std::dec;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD line_displacement = 0;
            if (SymGetLineFromAddr64(process, address, &line_displacement, &line) != FALSE) {
                output << '@' << line.FileName << ':' << line.LineNumber;
            }
        } else {
            HMODULE module = nullptr;
            if (GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(event.stack[index]),
                    &module) != FALSE) {
                wchar_t module_path[MAX_PATH]{};
                GetModuleFileNameW(module, module_path, MAX_PATH);
                output << utf8_from_wide(module_path);
            }
            output << "+0x" << std::hex << address << std::dec;
        }
    }
    output << ']';
    return output.str();
}

void write_event(std::ofstream& log, const DiagnosticEvent& event) {
    log << "event=" << event_kind_name(event.kind)
        << " seq=" << event.sequence
        << " api=" << api_name(event.api)
        << " pid=" << event.process_id
        << " tid=" << event.thread_id
        << " incident=" << event.incident_id
        << " qpc_begin=" << event.qpc_begin
        << " qpc_end=" << event.qpc_end
        << " elapsed_us=" << elapsed_microseconds(event.qpc_begin, event.qpc_end)
        << " socket=0x" << std::hex << event.socket
        << " handle=0x" << event.handle
        << " overlapped=0x" << event.overlapped
        << std::dec
        << " return=" << event.return_value
        << " raw_error=" << event.raw_error
        << " last_error=" << event.last_error
        << " wsa_error=" << event.wsa_error
        << " requested=" << event.requested_bytes
        << " completed=" << event.completed_bytes
        << " flags=0x" << std::hex << event.flags
        << " control=0x" << event.control_code
        << std::dec
        << " auxiliary=" << event.auxiliary
        << " note=\"" << escaped_note(event.note) << '"'
        << " stack=" << format_stack(event)
        << '\n';
}

DWORD WINAPI logger_thread_proc(void*) {
    try {
        std::ofstream log(
            std::filesystem::path(g_log_path),
            std::ios::out | std::ios::binary | std::ios::trunc);
        if (!log.is_open()) {
            return 1;
        }

        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        std::string search_path = utf8_from_wide(g_log_directory);
        std::string target_path = utf8_from_wide(g_target_path);
        std::string diagnostic_path = utf8_from_wide(g_diagnostic_path);
        if (!search_path.empty() && !target_path.empty()) {
            size_t separator = target_path.find_last_of("\\/");
            if (separator != std::string::npos) {
                search_path.append(";");
                search_path.append(target_path.substr(0, separator));
            }
        }
        SymInitialize(GetCurrentProcess(), search_path.empty() ? nullptr : search_path.c_str(), TRUE);

        FILETIME wall_clock{};
        GetSystemTimePreciseAsFileTime(&wall_clock);
        ULARGE_INTEGER wall_clock_value{};
        wall_clock_value.LowPart = wall_clock.dwLowDateTime;
        wall_clock_value.HighPart = wall_clock.dwHighDateTime;
        uint64_t wall_clock_qpc = qpc_now();

        log << "event=diagnostic_start pid=" << GetCurrentProcessId()
            << " target=\"" << escaped_note(target_path.c_str()) << '"'
            << " diagnostic_dll=\"" << escaped_note(diagnostic_path.c_str()) << '"'
            << " log=\"" << escaped_note(utf8_from_wide(g_log_path).c_str()) << '"'
            << " qpc_frequency=" << g_qpc_frequency
            << " wall_filetime_100ns=" << wall_clock_value.QuadPart
            << " wall_qpc=" << wall_clock_qpc
            << " hooks=" << g_hook_count.load(std::memory_order_relaxed)
            << " modules=" << g_module_count.load(std::memory_order_relaxed)
            << " exit_hook=" << (g_exit_hook_installed.load(std::memory_order_acquire) ? 1 : 0)
            << " crt_exit_hook="
            << (g_crt_exit_hook_installed.load(std::memory_order_acquire) ? 1 : 0)
            << " pending_capacity=" << kPendingCapacity
            << '\n';
        log.flush();
        if (g_logger_ready != nullptr) {
            SetEvent(g_logger_ready);
        }

        while (!g_stop.load(std::memory_order_acquire)) {
            DiagnosticEvent event{};
            bool wrote = false;
            while (dequeue_event(&event)) {
                if (event.sequence == 0) {
                    event.sequence = g_event_sequence.fetch_add(1, std::memory_order_relaxed);
                }
                write_event(log, event);
                wrote = true;
            }
            maybe_emit_incident_end(log);
            if (wrote) {
                log << "runtime dropped_events="
                    << g_dropped_events.load(std::memory_order_relaxed)
                    << " dropped_pending_entries="
                    << g_dropped_pending_entries.load(std::memory_order_relaxed)
                    << '\n';
                log.flush();
            }
            if (g_log_wake != nullptr) {
                ResetEvent(g_log_wake);
                WaitForSingleObject(g_log_wake, 100);
            } else {
                Sleep(100);
            }
        }

        DiagnosticEvent event{};
        while (dequeue_event(&event)) {
            write_event(log, event);
        }
        log << "event=diagnostic_stop dropped_events="
            << g_dropped_events.load(std::memory_order_relaxed)
            << " dropped_pending_entries="
            << g_dropped_pending_entries.load(std::memory_order_relaxed)
            << '\n';
        log.flush();
        SymCleanup(GetCurrentProcess());
    } catch (...) {
        return 2;
    }
    return 0;
}

void append_failure_message(const std::wstring& message) {
    if (g_log_path.empty()) {
        return;
    }
    HANDLE file = CreateFileW(
        g_log_path.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    std::string text = utf8_from_wide(message);
    text.append("\r\n");
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

void signal_status(bool success) {
    const wchar_t* variable = success
        ? kReadyEventVariable
        : kFailedEventVariable;
    std::wstring event_name = read_environment(variable);
    if (event_name.empty()) {
        return;
    }
    HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name.c_str());
    if (event != nullptr) {
        SetEvent(event);
        CloseHandle(event);
    }
}

int WSAAPI hook_recv(SOCKET, char*, int, int);
int WSAAPI hook_send(SOCKET, const char*, int, int);
int WSAAPI hook_wsa_recv(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
int WSAAPI hook_wsa_send(
    SOCKET,
    LPWSABUF,
    DWORD,
    LPDWORD,
    DWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
BOOL WSAAPI hook_wsa_get_overlapped_result(SOCKET, LPWSAOVERLAPPED, LPDWORD, BOOL, LPDWORD);
BOOL WINAPI hook_get_overlapped_result(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
BOOL WINAPI hook_get_queued_completion_status(HANDLE, LPDWORD, PULONG_PTR, LPOVERLAPPED*, DWORD);
BOOL WINAPI hook_get_queued_completion_status_ex(
    HANDLE,
    LPOVERLAPPED_ENTRY,
    ULONG,
    PULONG,
    DWORD,
    BOOL);
int WSAAPI hook_connect(SOCKET, const sockaddr*, int);
int WSAAPI hook_shutdown(SOCKET, int);
int WSAAPI hook_closesocket(SOCKET);
int WSAAPI hook_wsa_ioctl(
    SOCKET,
    DWORD,
    LPVOID,
    DWORD,
    LPVOID,
    DWORD,
    LPDWORD,
    LPWSAOVERLAPPED,
    LPWSAOVERLAPPED_COMPLETION_ROUTINE);
int WSAAPI hook_wsa_get_last_error();
BOOL WINAPI hook_read_file(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
BOOL WINAPI hook_write_file(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
BOOL WINAPI hook_read_file_ex(HANDLE, LPVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
BOOL WINAPI hook_write_file_ex(HANDLE, LPCVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
BOOL WINAPI hook_device_io_control(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
BOOL WINAPI hook_cancel_io_ex(HANDLE, LPOVERLAPPED);
HANDLE WINAPI hook_create_file_w(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
BOOL WINAPI hook_close_handle(HANDLE);
DWORD WINAPI hook_get_last_error();
NTSTATUS NTAPI hook_nt_read_file(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
NTSTATUS NTAPI hook_nt_write_file(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);
NTSTATUS NTAPI hook_nt_device_io_control_file(
    HANDLE,
    HANDLE,
    PVOID,
    PVOID,
    PVOID,
    ULONG,
    PVOID,
    ULONG,
    PVOID,
    ULONG);
NTSTATUS NTAPI hook_nt_create_file(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    PLARGE_INTEGER,
    ULONG,
    ULONG,
    ULONG,
    ULONG,
    PVOID,
    ULONG);
NTSTATUS NTAPI hook_nt_open_file(
    PHANDLE,
    ACCESS_MASK,
    POBJECT_ATTRIBUTES,
    PIO_STATUS_BLOCK,
    ULONG,
    ULONG);
ULONG NTAPI hook_rtl_nt_status_to_dos_error(NTSTATUS);
DWORD WINAPI hook_wait_for_single_object(HANDLE, DWORD);
VOID WINAPI hook_exit_process(UINT);
void __cdecl hook_crt_exit(int);
void __cdecl hook_crt_immediate_exit(int);

bool is_crt_runtime_module(const char* module_name) {
    if (module_name == nullptr) {
        return false;
    }
    return _stricmp(module_name, "ucrtbase.dll") == 0 ||
        _stricmp(module_name, "api-ms-win-crt-runtime-l1-1-0.dll") == 0;
}

bool patch_one_import(void** slot, const char* imported_module, const char* name) {
    if (slot == nullptr || name == nullptr) {
        return false;
    }
    void* replacement = nullptr;
    void* original = nullptr;

#define MATCH_IMPORT(import_name, field, hook_name) \
    if (_stricmp(name, import_name) == 0) { \
        replacement = reinterpret_cast<void*>(&hook_name); \
        original = reinterpret_cast<void*>(g_real.field); \
    }
    MATCH_IMPORT("recv", recv, hook_recv)
    else MATCH_IMPORT("send", send, hook_send)
    else MATCH_IMPORT("WSARecv", wsa_recv, hook_wsa_recv)
    else MATCH_IMPORT("WSASend", wsa_send, hook_wsa_send)
    else MATCH_IMPORT("WSAGetOverlappedResult", wsa_get_overlapped_result, hook_wsa_get_overlapped_result)
    else MATCH_IMPORT("GetOverlappedResult", get_overlapped_result, hook_get_overlapped_result)
    else MATCH_IMPORT("GetQueuedCompletionStatus", get_queued_completion_status, hook_get_queued_completion_status)
    else MATCH_IMPORT("GetQueuedCompletionStatusEx", get_queued_completion_status_ex, hook_get_queued_completion_status_ex)
    else MATCH_IMPORT("connect", connect, hook_connect)
    else MATCH_IMPORT("shutdown", shutdown, hook_shutdown)
    else MATCH_IMPORT("closesocket", close_socket, hook_closesocket)
    else MATCH_IMPORT("WSAIoctl", wsa_ioctl, hook_wsa_ioctl)
    else MATCH_IMPORT("WSAGetLastError", wsa_get_last_error, hook_wsa_get_last_error)
    else MATCH_IMPORT("ReadFile", read_file, hook_read_file)
    else MATCH_IMPORT("WriteFile", write_file, hook_write_file)
    else MATCH_IMPORT("ReadFileEx", read_file_ex, hook_read_file_ex)
    else MATCH_IMPORT("WriteFileEx", write_file_ex, hook_write_file_ex)
    else MATCH_IMPORT("DeviceIoControl", device_io_control, hook_device_io_control)
    else MATCH_IMPORT("CancelIoEx", cancel_io_ex, hook_cancel_io_ex)
    else MATCH_IMPORT("CreateFileW", create_file_w, hook_create_file_w)
    else MATCH_IMPORT("CloseHandle", close_handle, hook_close_handle)
    else MATCH_IMPORT("GetLastError", get_last_error, hook_get_last_error)
    else MATCH_IMPORT("NtReadFile", nt_read_file, hook_nt_read_file)
    else MATCH_IMPORT("NtWriteFile", nt_write_file, hook_nt_write_file)
    else MATCH_IMPORT("NtDeviceIoControlFile", nt_device_io_control_file, hook_nt_device_io_control_file)
    else MATCH_IMPORT("NtCreateFile", nt_create_file, hook_nt_create_file)
    else MATCH_IMPORT("NtOpenFile", nt_open_file, hook_nt_open_file)
    else MATCH_IMPORT("RtlNtStatusToDosError", rtl_nt_status_to_dos_error, hook_rtl_nt_status_to_dos_error)
    else MATCH_IMPORT("WaitForSingleObject", wait_for_single_object, hook_wait_for_single_object)
    else MATCH_IMPORT("ExitProcess", exit_process, hook_exit_process)
    else if (is_crt_runtime_module(imported_module) && _stricmp(name, "exit") == 0) {
        replacement = reinterpret_cast<void*>(&hook_crt_exit);
        original = reinterpret_cast<void*>(g_real.crt_exit);
    }
    else if (is_crt_runtime_module(imported_module) && _stricmp(name, "_exit") == 0) {
        replacement = reinterpret_cast<void*>(&hook_crt_immediate_exit);
        original = reinterpret_cast<void*>(g_real.crt_immediate_exit);
    }
#undef MATCH_IMPORT

    if (replacement == nullptr || original == nullptr) {
        return false;
    }
    void* current = *slot;
    if (current == replacement) {
        return false;
    }
    void* imported_original = nullptr;
    if (imported_module != nullptr) {
        HMODULE module = GetModuleHandleA(imported_module);
        if (module != nullptr) {
            imported_original = reinterpret_cast<void*>(GetProcAddress(module, name));
        }
    }
    // Do not overwrite a third-party hook.  The normal IAT value is the resolved export address.
    if (current != original && current != imported_original) {
        return false;
    }
    DWORD old_protection = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protection) == FALSE) {
        return false;
    }
    *slot = replacement;
    DWORD unused = 0;
    VirtualProtect(slot, sizeof(void*), old_protection, &unused);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    g_hook_count.fetch_add(1, std::memory_order_relaxed);
    if (_stricmp(name, "ExitProcess") == 0) {
        g_exit_hook_installed.store(true, std::memory_order_release);
    }
    if (is_crt_runtime_module(imported_module) &&
        (_stricmp(name, "exit") == 0 || _stricmp(name, "_exit") == 0)) {
        g_crt_exit_hook_installed.store(true, std::memory_order_release);
    }
    return true;
}

bool patch_module_imports_actual(HMODULE module) {
    if (module == nullptr || module == g_self_module) {
        return false;
    }
    auto* base = reinterpret_cast<BYTE*>(module);
    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    __try {
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return false;
        }
        auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return false;
        }
        const IMAGE_DATA_DIRECTORY& directory =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (directory.VirtualAddress == 0 || directory.Size == 0) {
            return false;
        }
        auto* imports = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + directory.VirtualAddress);
        bool patched = false;
        for (size_t descriptor_index = 0; descriptor_index < directory.Size / sizeof(*imports);
             ++descriptor_index, ++imports) {
            if (imports->Name == 0) {
                break;
            }
            if (imports->OriginalFirstThunk == 0 || imports->FirstThunk == 0) {
                continue;
            }
            auto* names = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imports->OriginalFirstThunk);
            auto* addresses = reinterpret_cast<PIMAGE_THUNK_DATA>(base + imports->FirstThunk);
            const char* imported_module = reinterpret_cast<const char*>(base + imports->Name);
            for (size_t thunk_index = 0; thunk_index < 65536 && names->u1.AddressOfData != 0;
                 ++thunk_index, ++names, ++addresses) {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                    continue;
                }
                auto* imported = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + names->u1.AddressOfData);
                patched |= patch_one_import(
                    reinterpret_cast<void**>(&addresses->u1.Function),
                    imported_module,
                    reinterpret_cast<const char*>(imported->Name));
            }
        }
        return patched;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool should_patch_module(HMODULE module) {
    if (module == nullptr || module == g_self_module) {
        return false;
    }
    if (module == GetModuleHandleW(nullptr)) {
        return true;
    }
    if (g_target_directory.empty()) {
        return false;
    }
    wchar_t module_path[32768]{};
    DWORD length = GetModuleFileNameW(module, module_path, static_cast<DWORD>(_countof(module_path)));
    if (length == 0 || length >= _countof(module_path)) {
        return false;
    }
    std::filesystem::path path(std::wstring(module_path, length));
    return _wcsicmp(path.parent_path().wstring().c_str(), g_target_directory.c_str()) == 0;
}

void scan_loaded_modules() {
    HMODULE modules[1024]{};
    DWORD bytes = 0;
    if (EnumProcessModules(
            GetCurrentProcess(),
            modules,
            static_cast<DWORD>(sizeof(modules)),
            &bytes) == FALSE) {
        return;
    }
    DWORD reported_count = bytes / sizeof(HMODULE);
    g_module_count.store(reported_count, std::memory_order_relaxed);
    DWORD count = reported_count < _countof(modules)
        ? reported_count
        : static_cast<DWORD>(_countof(modules));
    for (DWORD index = 0; index < count; ++index) {
        if (should_patch_module(modules[index])) {
            patch_module_imports_actual(modules[index]);
        }
    }
}

DWORD WINAPI module_scanner_thread_proc(void*) {
    while (!g_stop.load(std::memory_order_acquire)) {
        scan_loaded_modules();
        if (g_stop_event != nullptr) {
            WaitForSingleObject(g_stop_event, kScannerPeriodMilliseconds);
        } else {
            Sleep(kScannerPeriodMilliseconds);
        }
    }
    return 0;
}

void resolve_real_apis() {
    g_real.recv = resolve_api<RecvFn>(L"ws2_32.dll", "recv");
    g_real.send = resolve_api<SendFn>(L"ws2_32.dll", "send");
    g_real.wsa_recv = resolve_api<WsaRecvFn>(L"ws2_32.dll", "WSARecv");
    g_real.wsa_send = resolve_api<WsaSendFn>(L"ws2_32.dll", "WSASend");
    g_real.wsa_get_overlapped_result =
        resolve_api<WsaGetOverlappedResultFn>(L"ws2_32.dll", "WSAGetOverlappedResult");
    g_real.connect = resolve_api<ConnectFn>(L"ws2_32.dll", "connect");
    g_real.shutdown = resolve_api<ShutdownFn>(L"ws2_32.dll", "shutdown");
    g_real.close_socket = resolve_api<CloseSocketFn>(L"ws2_32.dll", "closesocket");
    g_real.wsa_ioctl = resolve_api<WsaIoctlFn>(L"ws2_32.dll", "WSAIoctl");
    g_real.wsa_get_last_error = resolve_api<WsaGetLastErrorFn>(L"ws2_32.dll", "WSAGetLastError");
    g_real.wsa_set_last_error = resolve_api<WsaSetLastErrorFn>(L"ws2_32.dll", "WSASetLastError");

    g_real.get_overlapped_result = resolve_api<GetOverlappedResultFn>(L"kernel32.dll", "GetOverlappedResult");
    g_real.get_queued_completion_status =
        resolve_api<GetQueuedCompletionStatusFn>(L"kernel32.dll", "GetQueuedCompletionStatus");
    g_real.get_queued_completion_status_ex =
        resolve_api<GetQueuedCompletionStatusExFn>(L"kernel32.dll", "GetQueuedCompletionStatusEx");
    g_real.read_file = resolve_api<ReadFileFn>(L"kernel32.dll", "ReadFile");
    g_real.write_file = resolve_api<WriteFileFn>(L"kernel32.dll", "WriteFile");
    g_real.read_file_ex = resolve_api<ReadFileExFn>(L"kernel32.dll", "ReadFileEx");
    g_real.write_file_ex = resolve_api<WriteFileExFn>(L"kernel32.dll", "WriteFileEx");
    g_real.device_io_control = resolve_api<DeviceIoControlFn>(L"kernel32.dll", "DeviceIoControl");
    g_real.cancel_io_ex = resolve_api<CancelIoExFn>(L"kernel32.dll", "CancelIoEx");
    g_real.create_file_w = resolve_api<CreateFileWFn>(L"kernel32.dll", "CreateFileW");
    g_real.close_handle = resolve_api<CloseHandleFn>(L"kernel32.dll", "CloseHandle");
    g_real.get_last_error = resolve_api<GetLastErrorFn>(L"kernel32.dll", "GetLastError");
    g_real.set_last_error = resolve_api<SetLastErrorFn>(L"kernel32.dll", "SetLastError");
    g_real.capture_stack = resolve_api<CaptureStackFn>(L"ntdll.dll", "RtlCaptureStackBackTrace");
    g_real.nt_read_file = resolve_api<NtReadFileFn>(L"ntdll.dll", "NtReadFile");
    g_real.nt_write_file = resolve_api<NtWriteFileFn>(L"ntdll.dll", "NtWriteFile");
    g_real.nt_device_io_control_file =
        resolve_api<NtDeviceIoControlFileFn>(L"ntdll.dll", "NtDeviceIoControlFile");
    g_real.nt_create_file = resolve_api<NtCreateFileFn>(L"ntdll.dll", "NtCreateFile");
    g_real.nt_open_file = resolve_api<NtOpenFileFn>(L"ntdll.dll", "NtOpenFile");
    g_real.rtl_nt_status_to_dos_error =
        resolve_api<RtlNtStatusToDosErrorFn>(L"ntdll.dll", "RtlNtStatusToDosError");
    g_real.wait_for_single_object =
        resolve_api<WaitForSingleObjectFn>(L"kernel32.dll", "WaitForSingleObject");
    g_real.exit_process = resolve_api<ExitProcessFn>(L"kernel32.dll", "ExitProcess");
    g_real.crt_exit = resolve_api<CrtExitFn>(L"ucrtbase.dll", "exit");
    g_real.crt_immediate_exit = resolve_api<CrtExitFn>(L"ucrtbase.dll", "_exit");
}

DWORD WINAPI diagnostic_worker_thread_proc(void*) {
    try {
        HMODULE pinned_module = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&diagnostic_worker_thread_proc),
                &pinned_module) == FALSE) {
            signal_status(false);
            return 12;
        }

        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        g_qpc_frequency = frequency.QuadPart > 0 ? static_cast<uint64_t>(frequency.QuadPart) : 1;

        g_log_directory = read_environment(kDiagnosticDirectoryVariable);
        if (g_log_directory.empty()) {
            wchar_t temp_path[MAX_PATH]{};
            DWORD length = GetTempPathW(MAX_PATH, temp_path);
            g_log_directory = length == 0 ? L"." : std::wstring(temp_path, length);
        }
        std::filesystem::create_directories(std::filesystem::path(g_log_directory));

        wchar_t target_path[MAX_PATH * 4]{};
        DWORD target_length = GetModuleFileNameW(nullptr, target_path, static_cast<DWORD>(_countof(target_path)));
        if (target_length != 0) {
            g_target_path.assign(target_path, target_length);
            g_target_directory = std::filesystem::path(g_target_path).parent_path().wstring();
        }
        wchar_t diagnostic_path[MAX_PATH * 4]{};
        DWORD diagnostic_length = GetModuleFileNameW(
            g_self_module,
            diagnostic_path,
            static_cast<DWORD>(_countof(diagnostic_path)));
        if (diagnostic_length != 0) {
            g_diagnostic_path.assign(diagnostic_path, diagnostic_length);
        }

        SYSTEMTIME time{};
        GetSystemTime(&time);
        std::wstringstream file_name;
        file_name << L"yumedisk-winapi-" << GetCurrentProcessId() << L"-"
                  << time.wYear << std::setfill(L'0') << std::setw(2) << time.wMonth
                  << std::setw(2) << time.wDay << L"-" << std::setw(2) << time.wHour
                  << std::setw(2) << time.wMinute << std::setw(2) << time.wSecond << L".log";
        g_log_path = (std::filesystem::path(g_log_directory) / file_name.str()).wstring();

        HANDLE test_file = CreateFileW(
            g_log_path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (test_file == INVALID_HANDLE_VALUE) {
            signal_status(false);
            return 1;
        }
        CloseHandle(test_file);

        g_event_ring = std::make_unique<RingSlot[]>(kEventRingCapacity);
        for (size_t index = 0; index < kEventRingCapacity; ++index) {
            g_event_ring[index].sequence.store(index, std::memory_order_relaxed);
        }
        g_log_wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_logger_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_log_wake == nullptr || g_stop_event == nullptr || g_logger_ready == nullptr) {
            append_failure_message(L"event creation failed");
            signal_status(false);
            return 2;
        }

        resolve_real_apis();
        if (g_real.recv == nullptr && g_real.send == nullptr && g_real.wsa_recv == nullptr &&
            g_real.wsa_send == nullptr) {
            append_failure_message(L"no Winsock API could be resolved");
            signal_status(false);
            return 3;
        }

        g_initialized.store(true, std::memory_order_release);
        scan_loaded_modules();
        if (g_hook_count.load(std::memory_order_acquire) == 0) {
            append_failure_message(L"no import-table hooks installed");
            signal_status(false);
            return 5;
        }

        g_logger_thread = CreateThread(nullptr, 0, logger_thread_proc, nullptr, 0, nullptr);
        if (g_logger_thread == nullptr) {
            append_failure_message(L"logger thread creation failed");
            signal_status(false);
            return 4;
        }

        HANDLE logger_wait_handles[] = {g_logger_ready, g_logger_thread};
        DWORD logger_status = WaitForMultipleObjects(
            static_cast<DWORD>(_countof(logger_wait_handles)),
            logger_wait_handles,
            FALSE,
            5000);
        if (logger_status != WAIT_OBJECT_0) {
            signal_status(false);
            g_stop.store(true, std::memory_order_release);
            SetEvent(g_stop_event);
            SetEvent(g_log_wake);
            return 6;
        }

        make_runtime_event("hooks_ready");
        g_scanner_thread = CreateThread(nullptr, 0, module_scanner_thread_proc, nullptr, 0, nullptr);
        if (g_scanner_thread == nullptr) {
            make_runtime_event("module_scanner_thread_creation_failed");
            signal_status(false);
            g_stop.store(true, std::memory_order_release);
            SetEvent(g_stop_event);
            SetEvent(g_log_wake);
            return 7;
        }
        signal_status(true);

        WaitForSingleObject(g_stop_event, INFINITE);
        g_stop.store(true, std::memory_order_release);
        if (g_log_wake != nullptr) {
            SetEvent(g_log_wake);
        }
        if (g_scanner_thread != nullptr) {
            WaitForSingleObject(g_scanner_thread, 1000);
        }
        if (g_logger_thread != nullptr) {
            WaitForSingleObject(g_logger_thread, 2000);
        }
        return 0;
    } catch (const std::exception&) {
        append_failure_message(L"diagnostic initialization exception");
        signal_status(false);
        return 10;
    } catch (...) {
        append_failure_message(L"diagnostic initialization exception");
        signal_status(false);
        return 11;
    }
}

} // namespace

// Hook declarations are kept in the implementation file so the DLL exports no diagnostic ABI.
// Definitions are appended below; the linker still sees their addresses through patch_one_import.

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = instance;
        DisableThreadLibraryCalls(instance);
        HANDLE worker = CreateThread(nullptr, 0, diagnostic_worker_thread_proc, nullptr, 0, nullptr);
        if (worker != nullptr) {
            CloseHandle(worker);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop.store(true, std::memory_order_release);
        if (g_stop_event != nullptr) {
            SetEvent(g_stop_event);
        }
        if (g_log_wake != nullptr) {
            SetEvent(g_log_wake);
        }
    }
    return TRUE;
}
