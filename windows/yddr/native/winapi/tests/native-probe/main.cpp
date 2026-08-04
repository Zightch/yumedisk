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

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace {

constexpr size_t kCapturedEventCapacity = 8192;

using GetAbiVersionFn = uint32_t(YDDR_WINAPI_CALL*)(YddrAbiVersion*);
using InitializeFn = uint32_t(YDDR_WINAPI_CALL*)(const YddrWinApiHost*);
using StartSessionFn = uint32_t(YDDR_WINAPI_CALL*)(const YddrWinApiSessionConfig*);
using StopSessionFn = uint32_t(YDDR_WINAPI_CALL*)(uint32_t);
using QueryStatusFn = uint32_t(YDDR_WINAPI_CALL*)(YddrWinApiStatus*);
using ShutdownFn = uint32_t(YDDR_WINAPI_CALL*)(uint32_t);
using FixtureGetLastErrorFn = DWORD(WINAPI*)();

struct Exports {
    GetAbiVersionFn get_abi_version = nullptr;
    InitializeFn initialize = nullptr;
    StartSessionFn start_session = nullptr;
    StopSessionFn stop_session = nullptr;
    QueryStatusFn query_status = nullptr;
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
    exports.stop_session = resolve<StopSessionFn>(module, "yddr_winapi_stop_session");
    exports.query_status = resolve<QueryStatusFn>(module, "yddr_winapi_query_status");
    exports.shutdown = resolve<ShutdownFn>(module, "yddr_winapi_shutdown");
    return exports;
}

bool exports_complete(const Exports& exports) {
    return exports.get_abi_version != nullptr && exports.initialize != nullptr &&
        exports.start_session != nullptr && exports.stop_session != nullptr &&
        exports.query_status != nullptr && exports.shutdown != nullptr;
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
    YddrWinApiSessionConfig first = session_config(10);
    YDDR_CHECK(exports.start_session(&first) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(exports.start_session(&first) == YDDR_WINAPI_RESULT_INVALID_STATE);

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

    WSADATA winsock{};
    YDDR_CHECK(WSAStartup(MAKEWORD(2, 2), &winsock) == 0);
    YddrWinApiSessionConfig second = session_config(11);
    YDDR_CHECK(exports.start_session(&second) == YDDR_WINAPI_RESULT_OK);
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
    SetLastError(0x4567);
    YDDR_CHECK(fixture_get_last_error() == 0x4567);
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
    WSAEventSelect(sockets.server, nullptr, 0);
    WSACloseEvent(completion_event);
    closesocket(sockets.server);
    closesocket(sockets.client);
    WSACleanup();

    YDDR_CHECK(exports.stop_session(5000) == YDDR_WINAPI_RESULT_OK);
    YDDR_CHECK(has_pending_and_completion(11));
    YDDR_CHECK(has_module_event(11, fixture));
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
