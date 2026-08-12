#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "yddr_winapi.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winternl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

extern "C" NTSYSAPI NTSTATUS NTAPI NtReadFile(
    HANDLE,
    HANDLE,
    PIO_APC_ROUTINE,
    PVOID,
    PIO_STATUS_BLOCK,
    PVOID,
    ULONG,
    PLARGE_INTEGER,
    PULONG);

constexpr size_t kCapturedEventCapacity = 8192;
constexpr uint64_t kWaitAggregationCalls = 4096;
constexpr DWORD kYumeDiskAppCommandControlCode = 0x00222402;
constexpr size_t kYumeDiskHeaderBytes = 48;

using GetAbiVersionFn = uint32_t(YDDR_WINAPI_CALL*)(YddrAbiVersion*);
using InitializeFn = uint32_t(YDDR_WINAPI_CALL*)(const YddrWinApiHost*);
using StartSessionFn = uint32_t(YDDR_WINAPI_CALL*)(const YddrWinApiSessionConfig*);
using ActivateIncidentFn = uint32_t(YDDR_WINAPI_CALL*)(const YddrWinApiIncidentActivation*);
using StopSessionFn = uint32_t(YDDR_WINAPI_CALL*)(uint32_t);
using QueryStatusFn = uint32_t(YDDR_WINAPI_CALL*)(YddrWinApiStatus*);
using QueryCoverageFn = uint32_t(YDDR_WINAPI_CALL*)(YddrWinApiCoverageQuery*);
using ShutdownFn = uint32_t(YDDR_WINAPI_CALL*)(uint32_t);
using FixtureGetLastErrorFn = DWORD(WINAPI*)();
using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using LdrGetProcedureAddressFn = NTSTATUS(NTAPI*)(PVOID, PANSI_STRING, ULONG, PVOID*);

struct Exports {
    GetAbiVersionFn get_abi_version = nullptr;
    InitializeFn initialize = nullptr;
    StartSessionFn start_session = nullptr;
    ActivateIncidentFn activate_incident = nullptr;
    StopSessionFn stop_session = nullptr;
    QueryStatusFn query_status = nullptr;
    QueryCoverageFn query_coverage = nullptr;
    ShutdownFn shutdown = nullptr;
};

struct EventCapture {
    SRWLOCK lock = SRWLOCK_INIT;
    std::array<YddrWinApiEvent, kCapturedEventCapacity> events{};
    size_t count = 0;
    std::atomic<bool> block_next{false};
    HANDLE callback_entered = nullptr;
    HANDLE callback_release = nullptr;
};

EventCapture g_capture;

bool check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "probe check failed at line %d: %s\n", line, expression);
    }
    return condition;
}

#define YDDR_CHECK(expression) \
    do { \
        if (!check((expression), #expression, __LINE__)) { \
            return 1; \
        } \
    } while (false)

template <typename Function>
Function resolve(HMODULE module, const char* name) {
    return reinterpret_cast<Function>(GetProcAddress(module, name));
}

uint32_t YDDR_WINAPI_CALL record_event(void* context, const YddrWinApiEvent* event) {
    if (context == nullptr || event == nullptr ||
        event->struct_bytes != sizeof(YddrWinApiEvent) ||
        event->schema_major != YDDR_WINAPI_EVENT_SCHEMA_MAJOR) {
        return YDDR_WINAPI_RESULT_ABI_MISMATCH;
    }
    auto* capture = static_cast<EventCapture*>(context);
    if (capture->block_next.exchange(false, std::memory_order_acq_rel)) {
        SetEvent(capture->callback_entered);
        (void)WaitForSingleObject(capture->callback_release, 5000);
    }
    AcquireSRWLockExclusive(&capture->lock);
    if (capture->count < capture->events.size()) {
        capture->events[capture->count++] = *event;
    }
    ReleaseSRWLockExclusive(&capture->lock);
    return YDDR_WINAPI_RESULT_OK;
}

Exports load_exports(HMODULE module) {
    Exports exports{};
    exports.get_abi_version = resolve<GetAbiVersionFn>(module, "yddr_winapi_get_abi_version");
    exports.initialize = resolve<InitializeFn>(module, "yddr_winapi_initialize");
    exports.start_session = resolve<StartSessionFn>(module, "yddr_winapi_start_session");
    exports.activate_incident =
        resolve<ActivateIncidentFn>(module, "yddr_winapi_activate_incident");
    exports.stop_session = resolve<StopSessionFn>(module, "yddr_winapi_stop_session");
    exports.query_status = resolve<QueryStatusFn>(module, "yddr_winapi_query_status");
    exports.query_coverage = resolve<QueryCoverageFn>(module, "yddr_winapi_query_coverage");
    exports.shutdown = resolve<ShutdownFn>(module, "yddr_winapi_shutdown");
    return exports;
}

bool exports_complete(const Exports& exports) {
    return exports.get_abi_version != nullptr && exports.initialize != nullptr &&
        exports.start_session != nullptr && exports.stop_session != nullptr &&
        exports.activate_incident != nullptr &&
        exports.query_status != nullptr && exports.query_coverage != nullptr &&
        exports.shutdown != nullptr;
}

YddrWinApiSessionConfig session_config(uint64_t generation) {
    YddrWinApiSessionConfig config{};
    config.struct_bytes = sizeof(config);
    config.session_generation = generation;
    config.session_id_high = 0x0123456789abcdefULL;
    config.session_id_low = generation;
    return config;
}

YddrWinApiStatus empty_status() {
    YddrWinApiStatus status{};
    status.struct_bytes = sizeof(status);
    status.abi = {sizeof(YddrAbiVersion), YDDR_ABI_MAJOR, YDDR_ABI_MINOR};
    return status;
}

size_t incident_event_count(uint64_t generation, uint64_t incident_id) {
    size_t count = 0;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation == generation && event.incident_id == incident_id) {
            ++count;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return count;
}

YddrWinApiIncidentActivation incident_activation(
    uint64_t generation,
    uint64_t incident_id,
    uint64_t until_qpc) {
    YddrWinApiIncidentActivation activation{};
    activation.struct_bytes = sizeof(activation);
    activation.session_generation = generation;
    activation.incident_id = incident_id;
    activation.until_qpc = until_qpc;
    return activation;
}

struct SocketPair {
    SOCKET client = INVALID_SOCKET;
    SOCKET server = INVALID_SOCKET;
};

SocketPair connected_sockets() {
    SocketPair pair{};
    SOCKET listener = WSASocketW(
        AF_INET,
        SOCK_STREAM,
        IPPROTO_TCP,
        nullptr,
        0,
        WSA_FLAG_OVERLAPPED);
    if (listener == INVALID_SOCKET) {
        return pair;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
        listen(listener, 1) == SOCKET_ERROR) {
        closesocket(listener);
        return pair;
    }
    int address_bytes = sizeof(address);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_bytes) == SOCKET_ERROR) {
        closesocket(listener);
        return pair;
    }
    pair.client = WSASocketW(
        AF_INET,
        SOCK_STREAM,
        IPPROTO_TCP,
        nullptr,
        0,
        WSA_FLAG_OVERLAPPED);
    if (pair.client == INVALID_SOCKET ||
        connect(pair.client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            SOCKET_ERROR) {
        if (pair.client != INVALID_SOCKET) {
            closesocket(pair.client);
        }
        pair.client = INVALID_SOCKET;
        closesocket(listener);
        return pair;
    }
    pair.server = accept(listener, nullptr, nullptr);
    closesocket(listener);
    if (pair.server == INVALID_SOCKET) {
        closesocket(pair.client);
        pair.client = INVALID_SOCKET;
    }
    return pair;
}

bool has_pending_and_completion(uint64_t generation) {
    uint64_t correlation = 0;
    bool pending = false;
    bool completion = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation != generation) {
            continue;
        }
        if (event.api == YDDR_WINAPI_API_WSA_RECV &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0 &&
            event.raw_error == WSA_IO_PENDING && event.correlation_id != 0) {
            pending = true;
            correlation = event.correlation_id;
        }
        if (event.api == YDDR_WINAPI_API_WSA_GET_OVERLAPPED_RESULT &&
            event.related_api == YDDR_WINAPI_API_WSA_RECV &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_COMPLETION) != 0 &&
            event.correlation_id != 0 && event.correlation_id == correlation) {
            completion = true;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return pending && completion;
}

bool has_correlated_completion(
    uint64_t generation,
    uint16_t submission_api,
    uint16_t completion_api) {
    std::array<uint64_t, kCapturedEventCapacity> pending{};
    size_t pending_count = 0;
    bool completion = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation != generation) {
            continue;
        }
        if (event.api == submission_api &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_PENDING) != 0 &&
            event.correlation_id != 0 && pending_count < pending.size()) {
            pending[pending_count++] = event.correlation_id;
        }
        if (event.api != completion_api || event.related_api != submission_api ||
            (event.flags & YDDR_WINAPI_EVENT_FLAG_COMPLETION) == 0) {
            continue;
        }
        for (size_t pending_index = 0; pending_index < pending_count; ++pending_index) {
            if (pending[pending_index] == event.correlation_id) {
                completion = true;
                break;
            }
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return completion;
}

bool has_module_event(uint64_t generation, HMODULE module) {
    bool found = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation == generation &&
            event.event_kind == YDDR_WINAPI_EVENT_MODULE_LOAD &&
            event.object == reinterpret_cast<uint64_t>(module)) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return found;
}

bool has_api_event(
    uint64_t generation,
    uint16_t api,
    uint16_t domain,
    uint32_t required_flags = 0) {
    bool found = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation == generation && event.api == api &&
            event.domain == domain && (event.flags & required_flags) == required_flags) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return found;
}

bool has_failed_api_event(
    uint64_t generation,
    uint16_t api,
    int32_t raw_error,
    uint32_t required_flags,
    uint32_t forbidden_flags) {
    bool found = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation == generation && event.api == api &&
            event.raw_error == raw_error &&
            (event.flags & required_flags) == required_flags &&
            (event.flags & forbidden_flags) == 0) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return found;
}

bool has_device_command(uint64_t generation, uint32_t command) {
    bool found = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation == generation &&
            (event.api == YDDR_WINAPI_API_DEVICE_IO_CONTROL ||
                event.api == YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE) &&
            event.control_code == kYumeDiskAppCommandControlCode &&
            event.device_command == command &&
            (event.flags & YDDR_WINAPI_EVENT_FLAG_DEVICE_COMMAND) != 0) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return found;
}

bool has_bounded_wait_aggregation(uint64_t generation, uint16_t api, uint64_t minimum_calls) {
    uint64_t aggregated_calls = 0;
    uint64_t sampled_details = 0;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        if (event.session_generation != generation || event.api != api) {
            continue;
        }
        if ((event.flags & YDDR_WINAPI_EVENT_FLAG_AGGREGATE) != 0) {
            aggregated_calls += event.object;
        }
        if ((event.flags & YDDR_WINAPI_EVENT_FLAG_SAMPLED) != 0) {
            ++sampled_details;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return aggregated_calls >= minimum_calls && sampled_details > 0 && sampled_details < 64;
}

bool find_slow_api_flags(
    uint64_t generation,
    uint16_t api,
    uint64_t minimum_duration_ticks,
    uint32_t* flags) {
    if (flags == nullptr) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&g_capture.lock);
    for (size_t index = 0; index < g_capture.count; ++index) {
        const YddrWinApiEvent& event = g_capture.events[index];
        const uint64_t duration = event.qpc_end >= event.qpc_begin
            ? event.qpc_end - event.qpc_begin
            : 0;
        if (event.session_generation == generation && event.api == api &&
            duration >= minimum_duration_ticks) {
            *flags = event.flags;
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_capture.lock);
    return found;
}

bool read_coverage(
    const Exports& exports,
    uint64_t generation,
    std::vector<YddrWinApiCoverageRecord>* records) {
    if (records == nullptr) {
        return false;
    }
    YddrWinApiCoverageQuery count{};
    count.struct_bytes = sizeof(count);
    count.abi = {sizeof(YddrAbiVersion), YDDR_ABI_MAJOR, YDDR_ABI_MINOR};
    count.session_generation = generation;
    if (exports.query_coverage(&count) != YDDR_WINAPI_RESULT_OK) {
        return false;
    }
    records->assign(count.total, YddrWinApiCoverageRecord{});
    if (count.total == 0) {
        return true;
    }
    YddrWinApiCoverageQuery query{};
    query.struct_bytes = sizeof(query);
    query.abi = {sizeof(YddrAbiVersion), YDDR_ABI_MAJOR, YDDR_ABI_MINOR};
    query.session_generation = generation;
    query.capacity = count.total;
    query.records = records->data();
    return exports.query_coverage(&query) == YDDR_WINAPI_RESULT_OK &&
        query.returned == count.total && query.total == count.total;
}

bool has_coverage(
    const std::vector<YddrWinApiCoverageRecord>& records,
    const char* function,
    uint16_t classification,
    uint16_t domain,
    uint16_t source = YDDR_WINAPI_COVERAGE_SOURCE_IMPORT) {
    for (const YddrWinApiCoverageRecord& record : records) {
        if (record.source == source && record.classification == classification &&
            record.domain == domain && _stricmp(record.function, function) == 0) {
            return true;
        }
    }
    return false;
}

bool import_coverage_is_classified(const std::vector<YddrWinApiCoverageRecord>& records) {
    bool classified = true;
    for (const YddrWinApiCoverageRecord& record : records) {
        if (record.source != YDDR_WINAPI_COVERAGE_SOURCE_IMPORT ||
            (record.classification != YDDR_WINAPI_COVERAGE_UNKNOWN &&
             record.classification != YDDR_WINAPI_COVERAGE_FAILED)) {
            continue;
        }
        classified = false;
        std::fprintf(
            stderr,
            "unclassified import coverage: classification=%u domain=%u reason=%u import=%s function=%s\n",
            record.classification,
            record.domain,
            record.reason,
            record.imported_module,
            record.function);
    }
    return classified;
}

bool exercise_sync_file_io() {
    wchar_t temporary[MAX_PATH]{};
    if (GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary) == 0) {
        return false;
    }
    const std::wstring path = std::wstring(temporary) + L"yddr-native-probe-" +
        std::to_wstring(GetCurrentProcessId()) + L".bin";
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    constexpr char payload[] = "yddr-file-domain";
    DWORD written = 0;
    bool success = WriteFile(file, payload, sizeof(payload), &written, nullptr) != FALSE &&
        written == sizeof(payload);
    LARGE_INTEGER start{};
    success = success && SetFilePointerEx(file, start, nullptr, FILE_BEGIN) != FALSE;
    char readback[sizeof(payload)]{};
    DWORD read = 0;
    success = success && ReadFile(file, readback, sizeof(readback), &read, nullptr) != FALSE &&
        read == sizeof(readback) && std::memcmp(readback, payload, sizeof(payload)) == 0;
    success = CloseHandle(file) != FALSE && success;
    (void)DeleteFileW(path.c_str());
    return success;
}

DWORD WINAPI concurrent_memory_worker(void*) {
    for (DWORD index = 0; index < 64; ++index) {
        void* memory = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (memory == nullptr || VirtualFree(memory, 0, MEM_RELEASE) == FALSE) {
            return 1;
        }
    }
    return 0;
}

bool exercise_thread_wait_and_memory() {
    constexpr size_t thread_count = 4;
    HANDLE threads[thread_count]{};
    for (HANDLE& thread : threads) {
        thread = CreateThread(nullptr, 0, &concurrent_memory_worker, nullptr, 0, nullptr);
        if (thread == nullptr) {
            return false;
        }
    }
    const DWORD wait = WaitForMultipleObjects(
        static_cast<DWORD>(thread_count), threads, TRUE, 5000);
    bool success = wait == WAIT_OBJECT_0;
    for (HANDLE thread : threads) {
        DWORD exit_code = 1;
        success = GetExitCodeThread(thread, &exit_code) != FALSE && exit_code == 0 && success;
        success = CloseHandle(thread) != FALSE && success;
    }
    void* memory = VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (memory == nullptr) {
        return false;
    }
    DWORD previous = 0;
    success = VirtualProtect(memory, 8192, PAGE_READONLY, &previous) != FALSE && success;
    success = VirtualFree(memory, 0, MEM_RELEASE) != FALSE && success;
    return success;
}

LONG CALLBACK probe_exception_handler(PEXCEPTION_POINTERS) {
    return EXCEPTION_CONTINUE_SEARCH;
}

bool exercise_exception_registration() {
    PVOID handler = AddVectoredExceptionHandler(1, &probe_exception_handler);
    if (handler == nullptr) {
        return false;
    }
    const bool removed = RemoveVectoredExceptionHandler(handler) != 0;
    LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(nullptr);
    (void)SetUnhandledExceptionFilter(previous);
    return removed;
}

bool exercise_dynamic_resolution() {
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (kernel == nullptr || ntdll == nullptr) {
        return false;
    }
    VirtualAllocFn get_proc_virtual_alloc = resolve<VirtualAllocFn>(kernel, "VirtualAlloc");
    LdrGetProcedureAddressFn ldr_get_procedure_address =
        resolve<LdrGetProcedureAddressFn>(ntdll, "LdrGetProcedureAddress");
    if (get_proc_virtual_alloc == nullptr || ldr_get_procedure_address == nullptr) {
        return false;
    }
    void* first = get_proc_virtual_alloc(
        nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    bool success = first != nullptr && VirtualFree(first, 0, MEM_RELEASE) != FALSE;

    char function_name[] = "VirtualAlloc";
    ANSI_STRING name{};
    name.Length = static_cast<USHORT>(std::strlen(function_name));
    name.MaximumLength = static_cast<USHORT>(name.Length + 1);
    name.Buffer = function_name;
    PVOID resolved = nullptr;
    const NTSTATUS status = ldr_get_procedure_address(kernel, &name, 0, &resolved);
    if (status < 0 || resolved == nullptr) {
        return false;
    }
    auto ldr_virtual_alloc = reinterpret_cast<VirtualAllocFn>(resolved);
    void* second = ldr_virtual_alloc(
        nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    success = second != nullptr && VirtualFree(second, 0, MEM_RELEASE) != FALSE && success;
    return success;
}

bool exercise_invalid_device_io() {
    DWORD returned = 0;
    std::array<uint8_t, kYumeDiskHeaderBytes> heartbeat{};
    const uint32_t heartbeat_command = 6;
    std::memcpy(
        heartbeat.data() + sizeof(uint32_t),
        &heartbeat_command,
        sizeof(heartbeat_command));
    SetLastError(0x7654);
    const BOOL device_result = DeviceIoControl(
        INVALID_HANDLE_VALUE,
        kYumeDiskAppCommandControlCode,
        heartbeat.data(),
        static_cast<DWORD>(heartbeat.size()),
        nullptr,
        0,
        &returned,
        nullptr);
    const DWORD device_error = GetLastError();
    std::array<uint8_t, kYumeDiskHeaderBytes> unknown{};
    const uint32_t unknown_command = 0xDEADBEEF;
    std::memcpy(
        unknown.data() + sizeof(uint32_t),
        &unknown_command,
        sizeof(unknown_command));
    SetLastError(0x7654);
    const BOOL unknown_result = DeviceIoControl(
        INVALID_HANDLE_VALUE,
        kYumeDiskAppCommandControlCode,
        unknown.data(),
        static_cast<DWORD>(unknown.size()),
        nullptr,
        0,
        &returned,
        nullptr);
    const DWORD unknown_error = GetLastError();
    SetLastError(0x7654);
    const BOOL cancel_result = CancelIo(INVALID_HANDLE_VALUE);
    const DWORD cancel_error = GetLastError();
    return device_result == FALSE && device_error == ERROR_INVALID_HANDLE &&
        unknown_result == FALSE && unknown_error == ERROR_INVALID_HANDLE &&
        cancel_result == FALSE && cancel_error == ERROR_INVALID_HANDLE;
}

bool exercise_iocp(SocketPair& sockets) {
    HANDLE port = CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sockets.server), nullptr, 0x55, 0);
    if (port == nullptr) {
        return false;
    }
    WSAOVERLAPPED overlapped{};
    char byte = 0;
    WSABUF buffer{1, &byte};
    DWORD received = 0;
    DWORD flags = 0;
    const int submit = WSARecv(
        sockets.server, &buffer, 1, &received, &flags, &overlapped, nullptr);
    const int submit_error = submit == SOCKET_ERROR ? WSAGetLastError() : 0;
    bool success = submit == SOCKET_ERROR && submit_error == WSA_IO_PENDING &&
        send(sockets.client, "i", 1, 0) == 1;
    OVERLAPPED_ENTRY entry{};
    ULONG removed = 0;
    success = GetQueuedCompletionStatusEx(port, &entry, 1, &removed, 5000, FALSE) != FALSE &&
        removed == 1 && entry.lpOverlapped == &overlapped &&
        entry.dwNumberOfBytesTransferred == 1 && byte == 'i' && success;
    success = CloseHandle(port) != FALSE && success;
    return success;
}

struct PipeWriterContext {
    const wchar_t* name = nullptr;
    DWORD error = ERROR_SUCCESS;
};

struct DelayedPipeWriterContext {
    HANDLE start = nullptr;
    HANDLE pipe = nullptr;
    DWORD error = ERROR_SUCCESS;
};

DWORD WINAPI delayed_pipe_writer(void* raw) {
    auto* context = static_cast<DelayedPipeWriterContext*>(raw);
    if (WaitForSingleObject(context->start, 5000) != WAIT_OBJECT_0) {
        context->error = ERROR_TIMEOUT;
        return 1;
    }
    Sleep(2100);
    const char payload = 'p';
    DWORD written = 0;
    const BOOL result = WriteFile(context->pipe, &payload, sizeof(payload), &written, nullptr);
    context->error = result != FALSE && written == sizeof(payload)
        ? ERROR_SUCCESS
        : GetLastError();
    return context->error == ERROR_SUCCESS ? 0 : 1;
}

bool exercise_expected_blocking_pipe_read() {
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (CreatePipe(&read_pipe, &write_pipe, nullptr, 0) == FALSE) {
        return false;
    }
    HANDLE start = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DelayedPipeWriterContext context{start, write_pipe, ERROR_SUCCESS};
    HANDLE writer = start != nullptr
        ? CreateThread(nullptr, 0, &delayed_pipe_writer, &context, 0, nullptr)
        : nullptr;
    bool success = start != nullptr && writer != nullptr;
    char payload = 0;
    DWORD read = 0;
    if (success) {
        success = SetEvent(start) != FALSE &&
            ReadFile(read_pipe, &payload, sizeof(payload), &read, nullptr) != FALSE &&
            payload == 'p' && read == sizeof(payload);
    }
    if (writer != nullptr) {
        success = WaitForSingleObject(writer, 5000) == WAIT_OBJECT_0 &&
            context.error == ERROR_SUCCESS && success;
        CloseHandle(writer);
    }
    if (start != nullptr) {
        CloseHandle(start);
    }
    CloseHandle(write_pipe);
    CloseHandle(read_pipe);
    return success;
}

bool exercise_failed_pipe_read() {
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (CreatePipe(&read_pipe, &write_pipe, nullptr, 0) == FALSE) {
        return false;
    }
    CloseHandle(write_pipe);
    char payload = 0;
    DWORD read = 0;
    SetLastError(ERROR_SUCCESS);
    const BOOL result = ReadFile(read_pipe, &payload, sizeof(payload), &read, nullptr);
    const DWORD error = GetLastError();
    CloseHandle(read_pipe);
    return result == FALSE && error == ERROR_BROKEN_PIPE;
}

DWORD WINAPI pipe_writer(void* raw) {
    auto* context = static_cast<PipeWriterContext*>(raw);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (DWORD attempt = 0; attempt < 50; ++attempt) {
        pipe = CreateFileW(
            context->name,
            GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_PIPE_BUSY) {
            context->error = error;
            return 1;
        }
        Sleep(10);
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        context->error = GetLastError();
        return 1;
    }
    Sleep(100);
    constexpr char payload[] = "native-pending";
    DWORD written = 0;
    const BOOL result = WriteFile(pipe, payload, sizeof(payload), &written, nullptr);
    context->error = result != FALSE && written == sizeof(payload)
        ? ERROR_SUCCESS
        : GetLastError();
    CloseHandle(pipe);
    return context->error == ERROR_SUCCESS ? 0 : 1;
}

bool exercise_nt_pending() {
    const std::wstring name = L"\\\\.\\pipe\\yddr-native-pending-" +
        std::to_wstring(GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(
        name.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        4096,
        4096,
        0,
        nullptr);
    if (server == INVALID_HANDLE_VALUE) {
        return false;
    }
    PipeWriterContext context{name.c_str(), ERROR_SUCCESS};
    HANDLE writer = CreateThread(nullptr, 0, &pipe_writer, &context, 0, nullptr);
    HANDLE connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (writer == nullptr || connect_event == nullptr) {
        if (writer != nullptr) {
            CloseHandle(writer);
        }
        CloseHandle(server);
        return false;
    }
    OVERLAPPED connection{};
    connection.hEvent = connect_event;
    const BOOL connected = ConnectNamedPipe(server, &connection);
    const DWORD connect_error = connected == FALSE ? GetLastError() : ERROR_SUCCESS;
    bool success = connected != FALSE || connect_error == ERROR_PIPE_CONNECTED ||
        (connect_error == ERROR_IO_PENDING &&
         WaitForSingleObject(connect_event, 5000) == WAIT_OBJECT_0);
    HANDLE read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    char buffer[64]{};
    IO_STATUS_BLOCK io_status{};
    constexpr NTSTATUS status_pending = static_cast<NTSTATUS>(0x00000103L);
    if (success && read_event != nullptr) {
        const NTSTATUS status = NtReadFile(
            server,
            read_event,
            nullptr,
            nullptr,
            &io_status,
            buffer,
            static_cast<ULONG>(sizeof(buffer)),
            nullptr,
            nullptr);
        success = status == status_pending &&
            WaitForSingleObject(read_event, 5000) == WAIT_OBJECT_0 &&
            io_status.Status >= 0 && io_status.Information == sizeof("native-pending");
    } else {
        success = false;
    }
    success = WaitForSingleObject(writer, 5000) == WAIT_OBJECT_0 &&
        context.error == ERROR_SUCCESS && success;
    if (read_event != nullptr) {
        CloseHandle(read_event);
    }
    CloseHandle(connect_event);
    CloseHandle(writer);
    DisconnectNamedPipe(server);
    CloseHandle(server);
    return success;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    YDDR_CHECK(argc == 3);
    HMODULE module = LoadLibraryExW(
        argv[1],
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    YDDR_CHECK(module != nullptr);
    const Exports exports = load_exports(module);
    YDDR_CHECK(exports_complete(exports));
    YDDR_CHECK(exports.get_abi_version(nullptr) == YDDR_WINAPI_RESULT_INVALID_ARGUMENT);

    YddrAbiVersion abi{};
    YDDR_CHECK(exports.get_abi_version(&abi) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(abi.struct_bytes == sizeof(abi));
    YDDR_CHECK(abi.major == YDDR_ABI_MAJOR && abi.minor == YDDR_ABI_MINOR);

    g_capture.callback_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_capture.callback_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    YDDR_CHECK(g_capture.callback_entered != nullptr && g_capture.callback_release != nullptr);

    YddrWinApiHost host{};
    host.struct_bytes = sizeof(host);
    host.abi = abi;
    host.context = &g_capture;
    host.record_event = &record_event;
    YddrWinApiHost incompatible = host;
    incompatible.abi.major += 1;
    YDDR_CHECK(exports.initialize(&incompatible) == YDDR_WINAPI_RESULT_ABI_MISMATCH);
    YDDR_CHECK(exports.initialize(&host) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.initialize(&host) == YDDR_WINAPI_RESULT_INVALID_STATE);

    YddrWinApiStatus invalid_status{};
    YDDR_CHECK(exports.query_status(&invalid_status) == YDDR_WINAPI_RESULT_INVALID_ARGUMENT);
    YddrWinApiStatus status = empty_status();
    YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(status.state == YDDR_WINAPI_STATE_INITIALIZED);
    YDDR_CHECK(status.hook_count != 0 && status.ring_capacity != 0);
    const uint32_t initial_hook_count = status.hook_count;

    YddrWinApiSessionConfig invalid_config{};
    YDDR_CHECK(exports.start_session(&invalid_config) == YDDR_WINAPI_RESULT_INVALID_ARGUMENT);
    YDDR_CHECK(exports.activate_incident(nullptr) == YDDR_WINAPI_RESULT_INVALID_ARGUMENT);
    YddrWinApiIncidentActivation inactive = incident_activation(10, 1001, 1);
    YDDR_CHECK(exports.activate_incident(&inactive) == YDDR_WINAPI_RESULT_INVALID_STATE);
    YddrWinApiSessionConfig first = session_config(10);
    YDDR_CHECK(exports.start_session(&first) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.start_session(&first) == YDDR_WINAPI_RESULT_INVALID_STATE);
    LARGE_INTEGER incident_now{};
    YDDR_CHECK(QueryPerformanceCounter(&incident_now) != FALSE);
    YddrWinApiIncidentActivation activation = incident_activation(
        10,
        1001,
        static_cast<uint64_t>(incident_now.QuadPart) + 1000000);
    YddrWinApiIncidentActivation invalid_activation{};
    YDDR_CHECK(
        exports.activate_incident(&invalid_activation) == YDDR_WINAPI_RESULT_INVALID_ARGUMENT);
    YddrWinApiIncidentActivation wrong_generation = activation;
    wrong_generation.session_generation = 11;
    YDDR_CHECK(
        exports.activate_incident(&wrong_generation) == YDDR_WINAPI_RESULT_INVALID_STATE);
    YDDR_CHECK(exports.activate_incident(&activation) == YDDR_WINAPI_RESULT_OK);
    status = empty_status();
    YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(status.active_incident_id == activation.incident_id);
    YDDR_CHECK(status.incident_until_qpc == activation.until_qpc);
    for (uint64_t index = 0; index < kWaitAggregationCalls; ++index) {
        Sleep(0);
    }

    ResetEvent(g_capture.callback_entered);
    ResetEvent(g_capture.callback_release);
    g_capture.block_next.store(true, std::memory_order_release);
    SetLastError(0x1234);
    YDDR_CHECK(GetLastError() == 0x1234);
    YDDR_CHECK(WaitForSingleObject(g_capture.callback_entered, 5000) == WAIT_OBJECT_0);
    YDDR_CHECK(exports.stop_session(1) == YDDR_WINAPI_RESULT_TIMEOUT);
    SetEvent(g_capture.callback_release);
    YDDR_CHECK(exports.stop_session(5000) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.stop_session(5000) == YDDR_WINAPI_RESULT_INVALID_STATE);
    YDDR_CHECK(incident_event_count(10, activation.incident_id) <= 1100);
    status = empty_status();
    YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(status.active_incident_id == 0 && status.incident_until_qpc == 0);

    WSADATA winsock{};
    YDDR_CHECK(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    YddrWinApiSessionConfig second = session_config(11);
    YDDR_CHECK(exports.start_session(&second) == YDDR_WINAPI_RESULT_OK);
    for (uint64_t index = 0; index < kWaitAggregationCalls; ++index) {
        Sleep(0);
    }
    HMODULE fixture = LoadLibraryExW(
        argv[2],
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    YDDR_CHECK(fixture != nullptr);
    FixtureGetLastErrorFn fixture_get_last_error = resolve<FixtureGetLastErrorFn>(
        fixture,
        "yddr_fixture_get_last_error");
    YDDR_CHECK(fixture_get_last_error != nullptr);
    const uint64_t scanner_deadline = GetTickCount64() + 5000;
    do {
        status = empty_status();
        YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
        if (status.hook_count > initial_hook_count) {
            break;
        }
        Sleep(10);
    } while (GetTickCount64() < scanner_deadline);
    YDDR_CHECK(status.hook_count > initial_hook_count);
    LARGE_INTEGER qpc_frequency{};
    YDDR_CHECK(QueryPerformanceFrequency(&qpc_frequency) != FALSE);
    Sleep(2100);
    uint32_t slow_sleep_flags = 0;
    const uint64_t slow_sleep_deadline = GetTickCount64() + 5000;
    bool slow_sleep_found = find_slow_api_flags(
        11,
        YDDR_WINAPI_API_SLEEP,
        static_cast<uint64_t>(qpc_frequency.QuadPart) * 2,
        &slow_sleep_flags);
    while (!slow_sleep_found && GetTickCount64() < slow_sleep_deadline) {
        Sleep(10);
        slow_sleep_found = find_slow_api_flags(
            11,
            YDDR_WINAPI_API_SLEEP,
            static_cast<uint64_t>(qpc_frequency.QuadPart) * 2,
            &slow_sleep_flags);
    }
    YDDR_CHECK(slow_sleep_found);
    YDDR_CHECK((slow_sleep_flags & YDDR_WINAPI_EVENT_FLAG_INCIDENT_START) == 0);
    YDDR_CHECK(exercise_expected_blocking_pipe_read());
    uint32_t slow_pipe_flags = 0;
    YDDR_CHECK(find_slow_api_flags(
        11,
        YDDR_WINAPI_API_READ_FILE,
        static_cast<uint64_t>(qpc_frequency.QuadPart) * 2,
        &slow_pipe_flags));
    YDDR_CHECK((slow_pipe_flags & YDDR_WINAPI_EVENT_FLAG_EXPECTED) != 0);
    YDDR_CHECK((slow_pipe_flags & YDDR_WINAPI_EVENT_FLAG_INCIDENT_START) == 0);
    YDDR_CHECK(exercise_failed_pipe_read());
    SetLastError(0x4567);
    YDDR_CHECK(fixture_get_last_error() == 0x4567);
    YDDR_CHECK(exercise_sync_file_io());
    YDDR_CHECK(exercise_thread_wait_and_memory());
    YDDR_CHECK(exercise_exception_registration());
    YDDR_CHECK(exercise_dynamic_resolution());
    YDDR_CHECK(exercise_invalid_device_io());
    SocketPair sockets = connected_sockets();
    YDDR_CHECK(sockets.client != INVALID_SOCKET && sockets.server != INVALID_SOCKET);

    WSAEVENT completion_event = WSACreateEvent();
    YDDR_CHECK(completion_event != WSA_INVALID_EVENT);
    WSAOVERLAPPED overlapped{};
    overlapped.hEvent = completion_event;
    char receive_byte = 0;
    WSABUF buffer{1, &receive_byte};
    DWORD received = 0;
    DWORD flags = 0;
    const int submit = WSARecv(
        sockets.server,
        &buffer,
        1,
        &received,
        &flags,
        &overlapped,
        nullptr);
    YDDR_CHECK(submit == SOCKET_ERROR);
    YDDR_CHECK(WSAGetLastError() == WSA_IO_PENDING);
    YDDR_CHECK(send(sockets.client, "x", 1, 0) == 1);
    YDDR_CHECK(WaitForSingleObject(completion_event, 5000) == WAIT_OBJECT_0);
    DWORD transferred = 0;
    DWORD completion_flags = 0;
    YDDR_CHECK(WSAGetOverlappedResult(
                   sockets.server,
                   &overlapped,
                   &transferred,
                   FALSE,
                   &completion_flags) != FALSE);
    YDDR_CHECK(transferred == 1 && receive_byte == 'x');
    YDDR_CHECK(exercise_iocp(sockets));
    YDDR_CHECK(exercise_nt_pending());
    WSAEventSelect(sockets.server, nullptr, 0);
    WSACloseEvent(completion_event);
    closesocket(sockets.server);
    closesocket(sockets.client);
    WSACleanup();

    YDDR_CHECK(exports.stop_session(5000) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(has_failed_api_event(
        11,
        YDDR_WINAPI_API_READ_FILE,
        ERROR_BROKEN_PIPE,
        YDDR_WINAPI_EVENT_FLAG_FAILED | YDDR_WINAPI_EVENT_FLAG_INCIDENT_START,
        YDDR_WINAPI_EVENT_FLAG_EXPECTED));
    YDDR_CHECK(has_bounded_wait_aggregation(
        11, YDDR_WINAPI_API_SLEEP, kWaitAggregationCalls));
    YDDR_CHECK(has_pending_and_completion(11));
    YDDR_CHECK(has_correlated_completion(
        11, YDDR_WINAPI_API_WSA_RECV, YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX));
    YDDR_CHECK(has_correlated_completion(
        11, YDDR_WINAPI_API_NT_READ_FILE, YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT));
    YDDR_CHECK(has_module_event(11, fixture));
    YDDR_CHECK(has_api_event(11, YDDR_WINAPI_API_READ_FILE, YDDR_WINAPI_DOMAIN_FILE_DEVICE));
    YDDR_CHECK(has_api_event(11, YDDR_WINAPI_API_WRITE_FILE, YDDR_WINAPI_DOMAIN_FILE_DEVICE));
    YDDR_CHECK(has_api_event(
        11,
        YDDR_WINAPI_API_DEVICE_IO_CONTROL,
        YDDR_WINAPI_DOMAIN_FILE_DEVICE,
        YDDR_WINAPI_EVENT_FLAG_FAILED));
    YDDR_CHECK(has_device_command(11, 6));
    YDDR_CHECK(has_device_command(11, 0xDEADBEEF));
    YDDR_CHECK(has_api_event(
        11,
        YDDR_WINAPI_API_CANCEL_IO,
        YDDR_WINAPI_DOMAIN_FILE_DEVICE,
        YDDR_WINAPI_EVENT_FLAG_FAILED));
    YDDR_CHECK(has_api_event(
        11, YDDR_WINAPI_API_WAIT_FOR_MULTIPLE_OBJECTS, YDDR_WINAPI_DOMAIN_WAIT_SYNC));
    YDDR_CHECK(has_api_event(
        11, YDDR_WINAPI_API_CREATE_THREAD, YDDR_WINAPI_DOMAIN_THREAD_PROCESS));
    YDDR_CHECK(has_api_event(
        11, YDDR_WINAPI_API_ADD_VECTORED_EXCEPTION_HANDLER,
        YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION));
    YDDR_CHECK(has_api_event(
        11, YDDR_WINAPI_API_VIRTUAL_ALLOC, YDDR_WINAPI_DOMAIN_MEMORY_TIME));
    YDDR_CHECK(has_api_event(
        11, YDDR_WINAPI_API_VIRTUAL_PROTECT, YDDR_WINAPI_DOMAIN_MEMORY_TIME));
    YDDR_CHECK(has_api_event(
        11,
        YDDR_WINAPI_API_GET_PROC_ADDRESS,
        YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION,
        YDDR_WINAPI_EVENT_FLAG_DYNAMIC_RESOLUTION));
    YDDR_CHECK(has_api_event(
        11,
        YDDR_WINAPI_API_LDR_GET_PROCEDURE_ADDRESS,
        YDDR_WINAPI_DOMAIN_MODULE_EXCEPTION,
        YDDR_WINAPI_EVENT_FLAG_DYNAMIC_RESOLUTION));
    std::vector<YddrWinApiCoverageRecord> coverage;
    YDDR_CHECK(read_coverage(exports, 11, &coverage));
    YDDR_CHECK(import_coverage_is_classified(coverage));
    YDDR_CHECK(has_coverage(
        coverage,
        "ReadFile",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_FILE_DEVICE));
    YDDR_CHECK(has_coverage(
        coverage,
        "CancelIo",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_FILE_DEVICE));
    YDDR_CHECK(has_coverage(
        coverage,
        "WaitForMultipleObjects",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_WAIT_SYNC));
    YDDR_CHECK(has_coverage(
        coverage,
        "CreateThread",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_THREAD_PROCESS));
    YDDR_CHECK(has_coverage(
        coverage,
        "VirtualAlloc",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_MEMORY_TIME,
        YDDR_WINAPI_COVERAGE_SOURCE_GET_PROC_ADDRESS));
    YDDR_CHECK(has_coverage(
        coverage,
        "VirtualAlloc",
        YDDR_WINAPI_COVERAGE_HOOKED,
        YDDR_WINAPI_DOMAIN_MEMORY_TIME,
        YDDR_WINAPI_COVERAGE_SOURCE_LDR_GET_PROCEDURE_ADDRESS));
    YDDR_CHECK(has_coverage(
        coverage,
        "yddr_fixture_get_last_error",
        YDDR_WINAPI_COVERAGE_UNKNOWN,
        YDDR_WINAPI_DOMAIN_UNKNOWN,
        YDDR_WINAPI_COVERAGE_SOURCE_GET_PROC_ADDRESS));
    YDDR_CHECK(FreeLibrary(fixture) != FALSE);
    status = empty_status();
    YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(status.state == YDDR_WINAPI_STATE_INITIALIZED);
    YDDR_CHECK(status.ring_depth == 0 && status.pending_depth == 0);
    YDDR_CHECK(status.in_flight_hooks == 0 && status.events_emitted != 0);
    YDDR_CHECK(status.dropped_ring == 0 && status.dropped_host == 0);

    YddrWinApiSessionConfig third = session_config(12);
    YDDR_CHECK(exports.start_session(&third) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.stop_session(5000) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.shutdown(5000) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.shutdown(5000) == YDDR_WINAPI_RESULT_OK);
    status = empty_status();
    YDDR_CHECK(exports.query_status(&status) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(status.state == YDDR_WINAPI_STATE_SHUTDOWN);

    CloseHandle(g_capture.callback_release);
    CloseHandle(g_capture.callback_entered);
    (void)FreeLibrary(module);
    std::puts("yddr-winapi native probe passed");
    return 0;
}
