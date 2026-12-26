#pragma once

#include <windows.h>
#include <winioctl.h>
#include "yumedisk_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(AK_BUILD_DLL)
#define AK_API __declspec(dllexport)
#else
#define AK_API __declspec(dllimport)
#endif

#define AK_CALL __cdecl

#define AK_VERSION_BE YUMEDISK_COMPONENT_VERSION_BE

/*
 * Session and disk handles are 32-bit implementation ids, not pointers.
 * Zero is never valid. A handle is only meaningful for the object kind that
 * produced it; after AkClose / AkRemoveDisk / an event-driven teardown it is
 * retired and every lookup returns AK_STATUS_NOT_FOUND without touching the
 * old object.
 */
typedef UINT32 AK_SESSION_HANDLE;
typedef UINT32 AK_DISK_HANDLE;

typedef LONG AK_STATUS;

#define AK_STATUS_SUCCESS ((AK_STATUS)0x00000000L)
#define AK_STATUS_UNSUCCESSFUL ((AK_STATUS)0xC0000001L)
#define AK_STATUS_TIMEOUT ((AK_STATUS)0x00000102L)
#define AK_STATUS_NO_MORE_ENTRIES ((AK_STATUS)0x8000001AL)
#define AK_STATUS_INVALID_PARAMETER ((AK_STATUS)0xC000000DL)
#define AK_STATUS_ACCESS_DENIED ((AK_STATUS)0xC0000022L)
#define AK_STATUS_NOT_FOUND ((AK_STATUS)0xC0000225L)
#define AK_STATUS_NOT_SUPPORTED ((AK_STATUS)0xC00000BBL)
#define AK_STATUS_INSUFFICIENT_RESOURCES ((AK_STATUS)0xC000009AL)
#define AK_STATUS_DEVICE_NOT_READY ((AK_STATUS)0xC00000A3L)
#define AK_STATUS_ALREADY_EXISTS ((AK_STATUS)0xC0000035L)
#define AK_STATUS_CANCELLED ((AK_STATUS)0xC0000120L)
#define AK_STATUS_DEVICE_BUSY ((AK_STATUS)0x80000011L)
#define AK_STATUS_DELETE_PENDING ((AK_STATUS)0xC0000056L)
#define AK_STATUS_SHARING_VIOLATION ((AK_STATUS)0xC0000043L)

typedef enum AK_LIFECYCLE_STATE {
    AkStateInit = 0,
    AkStateStarting = 1,
    AkStateRunning = 2,
    AkStateRemoving = 3,
    AkStateClosing = 4,
    AkStateClosed = 5,
    AkStateBroken = 6
} AK_LIFECYCLE_STATE;

typedef enum AK_RESPONSE_TYPE {
    AkResponseDiskOnline = 0,
    AkResponseDiskRemoved = 1
} AK_RESPONSE_TYPE;

typedef enum AK_SESSION_NOTICE_TYPE {
    AkSessionNoticeBroken = 0
} AK_SESSION_NOTICE_TYPE;

typedef enum AK_DISK_EVENT_TYPE {
    AkDiskEventReserved0 = 0,
    AkDiskEventDeviceRemoved = 1,
    AkDiskEventStopRequest = 2,
    /* Local completion of StopResponse, not a driver removal event. */
    AkDiskEventStopResult = 3
} AK_DISK_EVENT_TYPE;

/*
 * Only StopRequest consumes this return value: approve, veto, or fail.
 * Make reversible preparations only. Each delivered StopRequest is followed
 * on the same thread by one StopResult, even during teardown. Only approval
 * plus SUCCESS commits removal. In-flight callbacks and leases can outlive
 * StopResult. Keep disk_ctx until DeviceRemoved or explicit teardown.
 */
typedef enum AK_EVENT_RESULT {
    AkEventHandled = 0,
    AkEventNotHandled = 1,
    AkEventFailed = 2
} AK_EVENT_RESULT;

typedef VOID(AK_CALL* AK_LOG_FN)(
    void* log_ctx,
    INT level,
    const char* text);

typedef struct AK_OPEN_PARAMS {
    UINT32 InitialResponseQueueCapacity;
    UINT32 InitialSessionNoticeQueueCapacity;
    AK_LOG_FN LogFn;
    void* LogCtx;
} AK_OPEN_PARAMS;

typedef struct AK_DISK_PARAMS {
    /* 应用侧的关联 token（不进入驱动线协议）：只在 AppKernel 的应答里原样
       带回，供应用把异步应答对到自己管理的那块盘。 */
    UINT32 ClientToken;
    UINT32 SectorSize;
    UINT64 DiskSizeBytes;
    UINT32 QueueDepth;
    UINT32 WriteSlotBytes;
    UINT16 ReadWorkerCount;
    UINT16 WriteWorkerCount;
    UINT32 AckBatchMaxRanges;
    UINT32 ReadOnly;
    /*
     * 1 selects page delivery: MediaSection must be non-zero, AppKernel starts
     * no read/write workers and posts no batches, and only the control plane
     * (create/remove/events/heartbeat/queries) remains. 0 selects the slot
     * path and ignores MediaSection.
     */
    UINT32 PageDelivery;
    UINT64 MediaSection;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} AK_DISK_PARAMS;

typedef struct AK_READ_OP {
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT64 Lba;
    UINT64 OffsetBytes;
    UINT32 BlockCount;
    UINT32 DataLength;
    UINT32 Flags;
} AK_READ_OP;

typedef struct AK_WRITE_OP {
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT32 Seq;
    UINT32 TotalSeq;
    UINT64 Lba;
    UINT64 OffsetBytes;
    UINT32 ByteOffsetInWrite;
    UINT32 DataLength;
    UINT32 Flags;
} AK_WRITE_OP;

typedef struct AK_DISK_EVENT {
    AK_DISK_EVENT_TYPE Type;
    UINT64 DiskRuntimeId;
    /* StopRequest and StopResult share an attempt; DeviceRemoved carries 0. */
    UINT32 Flags;
    /* StopResult: SUCCESS commits an approval or acknowledges a veto/failure.
       On error undo this attempt's preparation. */
    AK_STATUS Status;
} AK_DISK_EVENT;

typedef struct AK_DISK_OPS {
    AK_STATUS(AK_CALL* read_bytes)(
        void* disk_ctx,
        const AK_READ_OP* op,
        void* out_buffer,
        UINT32* out_data_length);

    void* (AK_CALL* acquire_write_slot_buffer)(
        void* disk_ctx,
        UINT32 capacity);

    VOID (AK_CALL* release_write_slot_buffer)(
        void* disk_ctx,
        void* buffer,
        UINT32 capacity);

    AK_STATUS(AK_CALL* stage_write)(
        void* disk_ctx,
        const AK_WRITE_OP* op,
        void* slot_buffer,
        UINT32 slot_capacity,
        const void* data_buffer,
        UINT32 data_length,
        void** out_replacement_buffer);

    AK_EVENT_RESULT(AK_CALL* on_event)(
        void* disk_ctx,
        const AK_DISK_EVENT* event_record);

    /*
     * Called exactly once when a write event reaches a terminal state.
     * Success means every seq was acked and the host must commit this event's
     * staging; any other status means no further fragment will arrive and the
     * host must discard the event's staging.
     */
    VOID (AK_CALL* write_event_finished)(
        void* disk_ctx,
        UINT64 event_id,
        AK_STATUS status);

    AK_STATUS(AK_CALL* read_source)(
        void* disk_ctx,
        const AK_READ_OP* op,
        const void** out_source,
        UINT32* out_data_length);

    VOID(AK_CALL* release_read_sources)(
        void* disk_ctx,
        UINT32 lease_count);

    AK_STATUS(AK_CALL* write_target)(
        void* disk_ctx,
        const AK_WRITE_OP* op,
        void** out_target);

    VOID(AK_CALL* release_write_targets)(
        void* disk_ctx,
        UINT32 target_count);
} AK_DISK_OPS;

typedef struct AK_RESPONSE {
    AK_RESPONSE_TYPE Type;
    /* 该响应所属的盘句柄（应用在建盘时拿到）。 */
    UINT32 DiskHandle;
    /* 建盘时传入的 ClientToken，原样带回。 */
    UINT32 ClientToken;
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 Flags;
    AK_STATUS Status;
} AK_RESPONSE;

typedef struct AK_SESSION_NOTICE {
    AK_SESSION_NOTICE_TYPE Type;
    UINT32 Flags;
    AK_STATUS Status;
} AK_SESSION_NOTICE;

typedef struct AK_SESSION_STATE {
    AK_LIFECYCLE_STATE Lifecycle;
    UINT64 SessionId;
    BOOLEAN HeartbeatRunning;
    BOOLEAN TransportReady;
    UINT32 DiskCount;
    UINT32 AppKernelVersionBe;
    UINT32 KmdfVersionBe;
    UINT32 KmdfMaxDisks;
    AK_STATUS LastError;
} AK_SESSION_STATE;

typedef struct AK_DISK_STATE {
    AK_LIFECYCLE_STATE Lifecycle;
    UINT64 DiskRuntimeId;
    AK_STATUS LastError;
} AK_DISK_STATE;

typedef enum AK_DISK_WAIT_STAGE {
    AkDiskWaitStageIdle = 0,
    AkDiskWaitStageRemoveDiskRetry = 1,
    AkDiskWaitStageStopWorkersJoin = 2,
    AkDiskWaitStageHostCallbackDrain = 3,
    /* 4 and 5 are reserved: no code sets them. They stay in the enum so the
       numeric values of the remaining stages do not move. */
    AkDiskWaitStageStopWorkersRejoin = 4,
    AkDiskWaitStageSessionSweep = 5,
    AkDiskWaitStageTeardown = 6
} AK_DISK_WAIT_STAGE;

/*
 * Generation increments each time the disk enters a different non-idle
 * stage; it does not reset when the stage ends, so two separate waits that
 * happen to use the same stage are distinguishable.
 */
typedef struct AK_DISK_WAIT_STATE {
    AK_DISK_WAIT_STAGE Stage;
    UINT32 DiskHandle;
    UINT32 ClientToken;
    UINT32 Generation;
    UINT64 StageStartTick;
    UINT64 StageElapsedMs;
    UINT32 HostCallbacksActive;
    UINT32 WorkersTotal;
    UINT32 WorkersRemaining;
} AK_DISK_WAIT_STATE;

typedef struct AK_SESSION_STATS {
    UINT64 HeartbeatSent;
    UINT64 CommandFailures;
    UINT64 ProtocolFailures;
    UINT64 ResponsesQueued;
    UINT64 ResponsesDropped;
    UINT64 SessionNoticesQueued;
    UINT64 SessionNoticesDropped;
} AK_SESSION_STATS;

typedef struct AK_COMPONENT_VERSIONS {
    UINT32 AppKernelVersionBe;
    UINT32 KmdfVersionBe;
    UINT32 KmdfMaxDisks;
} AK_COMPONENT_VERSIONS;

typedef struct AK_DISK_STATS {
    UINT64 ReadSlotPosts;
    UINT64 ReadSlotCompletions;
    UINT64 ReadAckCommands;
    UINT64 WriteSlotPosts;
    UINT64 WriteSlotCompletions;
    UINT64 WriteAckFlushes;
    UINT64 WriteAckRanges;
    UINT64 WriteAckRangeFailures;
} AK_DISK_STATS;

AK_API AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION_HANDLE* out_session);

/* Synchronous close owner. Non-owners return immediately. */
AK_API VOID AK_CALL AkClose(
    AK_SESSION_HANDLE session);

AK_API AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION_HANDLE session);

AK_API AK_STATUS AK_CALL AkQuerySessionState(
    AK_SESSION_HANDLE session,
    AK_SESSION_STATE* out_state);

AK_API AK_STATUS AK_CALL AkQuerySessionStats(
    AK_SESSION_HANDLE session,
    AK_SESSION_STATS* out_stats);

AK_API AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions);

AK_API AK_STATUS AK_CALL AkWaitResponse(
    AK_SESSION_HANDLE session,
    DWORD timeout_ms,
    AK_RESPONSE* out_response);

AK_API AK_STATUS AK_CALL AkPollResponse(
    AK_SESSION_HANDLE session,
    AK_RESPONSE* out_response);

AK_API AK_STATUS AK_CALL AkWaitSessionNotice(
    AK_SESSION_HANDLE session,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice);

AK_API AK_STATUS AK_CALL AkPollSessionNotice(
    AK_SESSION_HANDLE session,
    AK_SESSION_NOTICE* out_notice);

AK_API AK_STATUS AK_CALL AkCreateDisk(
    AK_SESSION_HANDLE session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK_HANDLE* out_disk);

AK_API AK_STATUS AK_CALL AkRemoveDisk(
    AK_DISK_HANDLE disk);

AK_API AK_STATUS AK_CALL AkNotifyDiskDataChanged(
    AK_DISK_HANDLE disk);

AK_API AK_STATUS AK_CALL AkQueryDiskState(
    AK_DISK_HANDLE disk,
    AK_DISK_STATE* out_state);

AK_API AK_STATUS AK_CALL AkQueryDiskStats(
    AK_DISK_HANDLE disk,
    AK_DISK_STATS* out_stats);

AK_API AK_STATUS AK_CALL AkQueryDiskWaitState(
    AK_DISK_HANDLE disk,
    AK_DISK_WAIT_STATE* out_state);

#ifdef __cplusplus
}
#endif
