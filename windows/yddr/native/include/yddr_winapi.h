#pragma once

#include "yddr_abi.h"

#include <stdint.h>

#if defined(_WIN32)
#define YDDR_WINAPI_EXPORT __declspec(dllexport)
#define YDDR_WINAPI_CALL __cdecl
#else
#define YDDR_WINAPI_EXPORT
#define YDDR_WINAPI_CALL
#endif

#define YDDR_WINAPI_EVENT_SCHEMA_MAJOR 1
#define YDDR_WINAPI_EVENT_SCHEMA_MINOR 0
#define YDDR_WINAPI_STACK_CAPACITY 32

typedef enum YddrWinApiResult {
    YDDR_WINAPI_RESULT_OK = 0,
    YDDR_WINAPI_RESULT_INVALID_ARGUMENT = 1,
    YDDR_WINAPI_RESULT_ABI_MISMATCH = 2,
    YDDR_WINAPI_RESULT_INVALID_STATE = 3,
    YDDR_WINAPI_RESULT_SYSTEM_ERROR = 4,
    YDDR_WINAPI_RESULT_TIMEOUT = 5,
    YDDR_WINAPI_RESULT_NO_HOOKS = 6
} YddrWinApiResult;

typedef enum YddrWinApiLifecycleState {
    YDDR_WINAPI_STATE_UNINITIALIZED = 0,
    YDDR_WINAPI_STATE_INITIALIZED = 1,
    YDDR_WINAPI_STATE_RUNNING = 2,
    YDDR_WINAPI_STATE_STOPPING = 3,
    YDDR_WINAPI_STATE_SHUTDOWN = 4,
    YDDR_WINAPI_STATE_FAILED = 5
} YddrWinApiLifecycleState;

typedef enum YddrWinApiEventKind {
    YDDR_WINAPI_EVENT_API_RETURN = 1,
    YDDR_WINAPI_EVENT_RUNTIME = 2,
    YDDR_WINAPI_EVENT_MODULE_LOAD = 3
} YddrWinApiEventKind;

typedef enum YddrWinApiApi {
    YDDR_WINAPI_API_NONE = 0,
    YDDR_WINAPI_API_RECV = 1,
    YDDR_WINAPI_API_SEND = 2,
    YDDR_WINAPI_API_WSA_RECV = 3,
    YDDR_WINAPI_API_WSA_SEND = 4,
    YDDR_WINAPI_API_WSA_GET_OVERLAPPED_RESULT = 5,
    YDDR_WINAPI_API_GET_OVERLAPPED_RESULT = 6,
    YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS = 7,
    YDDR_WINAPI_API_GET_QUEUED_COMPLETION_STATUS_EX = 8,
    YDDR_WINAPI_API_CONNECT = 9,
    YDDR_WINAPI_API_SHUTDOWN = 10,
    YDDR_WINAPI_API_CLOSE_SOCKET = 11,
    YDDR_WINAPI_API_WSA_IOCTL = 12,
    YDDR_WINAPI_API_WSA_GET_LAST_ERROR = 13,
    YDDR_WINAPI_API_READ_FILE = 14,
    YDDR_WINAPI_API_WRITE_FILE = 15,
    YDDR_WINAPI_API_READ_FILE_EX = 16,
    YDDR_WINAPI_API_WRITE_FILE_EX = 17,
    YDDR_WINAPI_API_DEVICE_IO_CONTROL = 18,
    YDDR_WINAPI_API_CANCEL_IO_EX = 19,
    YDDR_WINAPI_API_CREATE_FILE_W = 20,
    YDDR_WINAPI_API_CLOSE_HANDLE = 21,
    YDDR_WINAPI_API_GET_LAST_ERROR = 22,
    YDDR_WINAPI_API_NT_READ_FILE = 23,
    YDDR_WINAPI_API_NT_WRITE_FILE = 24,
    YDDR_WINAPI_API_NT_DEVICE_IO_CONTROL_FILE = 25,
    YDDR_WINAPI_API_RTL_NT_STATUS_TO_DOS_ERROR = 26,
    YDDR_WINAPI_API_WAIT_FOR_SINGLE_OBJECT = 27,
    YDDR_WINAPI_API_NT_CREATE_FILE = 28,
    YDDR_WINAPI_API_NT_OPEN_FILE = 29
} YddrWinApiApi;

enum {
    YDDR_WINAPI_EVENT_FLAG_FAILED = 1u << 0,
    YDDR_WINAPI_EVENT_FLAG_PENDING = 1u << 1,
    YDDR_WINAPI_EVENT_FLAG_COMPLETION = 1u << 2,
    YDDR_WINAPI_EVENT_FLAG_STACK = 1u << 3,
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_START = 1u << 4,
    YDDR_WINAPI_EVENT_FLAG_INCIDENT_ACTIVE = 1u << 5,
    YDDR_WINAPI_EVENT_FLAG_NATIVE_STATUS = 1u << 6
};

typedef struct YddrWinApiEvent {
    uint32_t struct_bytes;
    uint16_t schema_major;
    uint16_t schema_minor;
    uint16_t event_kind;
    uint16_t api;
    uint16_t related_api;
    uint16_t reserved0;
    uint32_t flags;
    uint32_t stack_count;
    uint64_t sequence;
    uint64_t session_generation;
    uint64_t incident_id;
    uint64_t correlation_id;
    uint64_t qpc_begin;
    uint64_t qpc_end;
    uint64_t submitted_qpc;
    uint64_t object;
    uint64_t overlapped;
    int64_t return_value;
    uint64_t auxiliary;
    uint32_t process_id;
    uint32_t thread_id;
    int32_t raw_error;
    uint32_t last_error;
    int32_t wsa_error;
    uint32_t requested_bytes;
    uint32_t completed_bytes;
    uint32_t control_code;
    uint32_t reserved1;
    uint64_t stack[YDDR_WINAPI_STACK_CAPACITY];
} YddrWinApiEvent;

typedef uint32_t(YDDR_WINAPI_CALL* YddrWinApiRecordEventFn)(
    void* context,
    const YddrWinApiEvent* event);

typedef struct YddrWinApiHost {
    uint32_t struct_bytes;
    YddrAbiVersion abi;
    void* context;
    YddrWinApiRecordEventFn record_event;
} YddrWinApiHost;

typedef struct YddrWinApiSessionConfig {
    uint32_t struct_bytes;
    uint32_t reserved;
    uint64_t session_generation;
    uint64_t session_id_high;
    uint64_t session_id_low;
} YddrWinApiSessionConfig;

typedef struct YddrWinApiStatus {
    uint32_t struct_bytes;
    YddrAbiVersion abi;
    uint32_t state;
    uint32_t last_result;
    uint32_t system_error;
    uint32_t reserved;
    uint64_t session_generation;
    uint64_t events_emitted;
    uint64_t dropped_ring;
    uint64_t dropped_host;
    uint64_t dropped_pending;
    uint32_t hook_count;
    uint32_t module_count;
    uint32_t ring_capacity;
    uint32_t ring_depth;
    uint32_t pending_depth;
    uint32_t in_flight_hooks;
} YddrWinApiStatus;

#ifdef __cplusplus
extern "C" {
#endif

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_get_abi_version(
    YddrAbiVersion* version);

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_initialize(
    const YddrWinApiHost* host);

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_start_session(
    const YddrWinApiSessionConfig* config);

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_stop_session(
    uint32_t timeout_ms);

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_query_status(
    YddrWinApiStatus* status);

YDDR_WINAPI_EXPORT uint32_t YDDR_WINAPI_CALL yddr_winapi_shutdown(
    uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
