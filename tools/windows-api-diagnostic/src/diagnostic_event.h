#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>

#include <stdint.h>

constexpr uint32_t YUME_DIAGNOSTIC_STACK_DEPTH = 32;
constexpr uint32_t YUME_DIAGNOSTIC_NOTE_BYTES = 256;

enum class DiagnosticEventKind : uint32_t {
    ApiReturn = 1,
    IncidentBegin = 2,
    IncidentEnd = 3,
    Runtime = 4,
};

enum class DiagnosticApi : uint32_t {
    None = 0,
    Recv = 1,
    Send = 2,
    WsaRecv = 3,
    WsaSend = 4,
    WsaGetOverlappedResult = 5,
    GetOverlappedResult = 6,
    GetQueuedCompletionStatus = 7,
    GetQueuedCompletionStatusEx = 8,
    Connect = 9,
    Shutdown = 10,
    CloseSocket = 11,
    WsaIoctl = 12,
    WsaGetLastError = 13,
    ReadFile = 14,
    WriteFile = 15,
    ReadFileEx = 16,
    WriteFileEx = 17,
    DeviceIoControl = 18,
    CancelIoEx = 19,
    CreateFileW = 20,
    CloseHandle = 21,
    GetLastError = 22,
    NtReadFile = 23,
    NtWriteFile = 24,
    NtDeviceIoControlFile = 25,
    RtlNtStatusToDosError = 26,
    WaitForSingleObject = 27,
    NtCreateFile = 28,
    NtOpenFile = 29,
};

struct DiagnosticEvent {
    uint64_t sequence;
    DiagnosticEventKind kind;
    DiagnosticApi api;
    uint32_t process_id;
    uint32_t thread_id;
    uint64_t incident_id;
    uint64_t qpc_begin;
    uint64_t qpc_end;
    uintptr_t socket;
    uintptr_t handle;
    uintptr_t overlapped;
    int64_t return_value;
    int32_t raw_error;
    uint32_t last_error;
    int32_t wsa_error;
    uint32_t requested_bytes;
    uint32_t completed_bytes;
    uint32_t flags;
    uint32_t control_code;
    uint64_t auxiliary;
    uint32_t stack_count;
    void* stack[YUME_DIAGNOSTIC_STACK_DEPTH];
    char note[YUME_DIAGNOSTIC_NOTE_BYTES];
};
