#pragma once

#include <windows.h>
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

/* opaque 会话句柄。值同样是实现内部的 64 位 id 编码，不是可解引用指针：
   宿主不得解引用、做指针算术或按大小比较。AkOpen 成功后句柄一直有效，直到
   AkClose 把它 retire；之后再用它调用任何 session API 返回
   AK_STATUS_NOT_FOUND（AkClose 本身幂等返回），不会访问已释放内存。
   NULL 返回 AK_STATUS_INVALID_PARAMETER。当前只支持 x64。 */
typedef struct AK_SESSION AK_SESSION;
/* opaque 盘句柄。值是实现内部的 64 位 id 编码，不是可解引用指针：
   宿主不得解引用、做指针算术或按大小比较。AkCreateDisk 成功后句柄一直有效，
   直到 AkRemoveDisk 成功、会话 sweep/close retire 它；之后用它调用任一句柄
   API 返回 AK_STATUS_NOT_FOUND，不会崩溃。NULL 返回
   AK_STATUS_INVALID_PARAMETER。当前只支持 x64。 */
typedef struct AK_DISK AK_DISK;

typedef LONG AK_STATUS;

#define AK_STATUS_SUCCESS ((AK_STATUS)0x00000000L)
#define AK_STATUS_UNSUCCESSFUL ((AK_STATUS)0xC0000001L)
#define AK_STATUS_TIMEOUT ((AK_STATUS)0x00000102L)
#define AK_STATUS_NO_MORE_ENTRIES ((AK_STATUS)0x8000001AL)
#define AK_STATUS_INVALID_PARAMETER ((AK_STATUS)0xC000000DL)
#define AK_STATUS_NOT_FOUND ((AK_STATUS)0xC0000225L)
#define AK_STATUS_NOT_SUPPORTED ((AK_STATUS)0xC00000BBL)
#define AK_STATUS_INSUFFICIENT_RESOURCES ((AK_STATUS)0xC000009AL)
#define AK_STATUS_DEVICE_NOT_READY ((AK_STATUS)0xC00000A3L)
#define AK_STATUS_ALREADY_EXISTS ((AK_STATUS)0xC0000035L)
#define AK_STATUS_CANCELLED ((AK_STATUS)0xC0000120L)
#define AK_STATUS_DEVICE_BUSY ((AK_STATUS)0x80000011L)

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
    AkResponseDiskRemoved = 1,
    AkResponseWriteFinalCommitted = 2,
    AkResponseWriteFinalRejected = 3
} AK_RESPONSE_TYPE;

typedef enum AK_SESSION_NOTICE_TYPE {
    AkSessionNoticeBroken = 0
} AK_SESSION_NOTICE_TYPE;

typedef enum AK_DISK_EVENT_TYPE {
    AkDiskEventReserved0 = 0,
    /* 系统把该 target 的磁盘设备移除了。 */
    AkDiskEventTargetRemoved = 1,
    /* 系统弹出时驱动已在途写排空，应用应接管 staging 后回
       AkReportStagingAdopted；否则弹出 SRB 会在 3 秒后超时失败。 */
    AkDiskEventStopPending = 2
} AK_DISK_EVENT_TYPE;

typedef VOID(AK_CALL* AK_LOG_FN)(
    void* log_ctx,
    INT level,
    const char* text);

typedef struct AK_OPEN_PARAMS {
    UINT32 HeartbeatIntervalMs;
    UINT32 InitialResponseQueueCapacity;
    UINT32 InitialSessionNoticeQueueCapacity;
    AK_LOG_FN LogFn;
    void* LogCtx;
} AK_OPEN_PARAMS;

typedef struct AK_DISK_PARAMS {
    UINT32 TargetId;
    UINT32 SectorSize;
    UINT64 DiskSizeBytes;
    UINT32 QueueDepth;
    UINT32 WriteSlotBytes;
    UINT32 ReadSplitBytes;
    UINT16 ReadWorkerCount;
    UINT16 WriteWorkerCount;
    UINT32 AckBatchMaxRanges;
    UINT32 ReadOnly;
    UINT64 MediaSection;
    WCHAR FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS];
} AK_DISK_PARAMS;

typedef struct AK_READ_OP {
    UINT32 TargetId;
    UINT64 DiskRuntimeId;
    UINT64 EventId;
    UINT64 Lba;
    UINT64 OffsetBytes;
    UINT32 BlockCount;
    UINT32 DataLength;
    UINT32 Flags;
} AK_READ_OP;

typedef struct AK_WRITE_OP {
    UINT32 TargetId;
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
    UINT32 TargetId;
    UINT64 DiskRuntimeId;
    /* 驱动事件的原始 Flags。StopPending 时是本次接管的 attempt 号，宿主
       回 AkReportStagingAdopted 时必须原样传回。 */
    UINT32 Flags;
    AK_STATUS Status;
} AK_DISK_EVENT;

typedef struct AK_DISK_OPS {
    AK_STATUS(AK_CALL* read_bytes)(
        void* disk_ctx,
        const AK_READ_OP* op,
        void* out_buffer,
        UINT32* out_data_length);

    /* The write slot buffer is allocated by the host, not by AppKernel, because
       `stage_write` can take ownership of it instead of copying its payload:
       the bytes then travel from the SRB into the slot and on into media with
       no staging copy in between. A successful `stage_write` consumes
       `slot_buffer` and returns a replacement in `out_replacement_buffer`; any
       other status leaves the buffer with AppKernel. The slot hands its last
       buffer back through `release_write_slot_buffer` when it is destroyed. */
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

    VOID(AK_CALL* on_event)(
        void* disk_ctx,
        const AK_DISK_EVENT* event_record);

    /* Hand back a pointer to the bytes of a read that can be served straight
       from media, so the caller skips its own copy and the miniport copies
       media -> SRB instead of buffer -> SRB. AK_STATUS_NOT_SUPPORTED means the
       read has to go through read_bytes (a staging overlay covers it, or the
       media cannot expose its buffer). Every successful call takes one lease
       that keeps commits from touching media; release_read_sources drops the
       leases once the command carrying those acks has been settled. */
    AK_STATUS(AK_CALL* read_source)(
        void* disk_ctx,
        const AK_READ_OP* op,
        const void** out_source,
        UINT32* out_data_length);

    VOID(AK_CALL* release_read_sources)(
        void* disk_ctx,
        UINT32 lease_count);

    /* The write-side mirror of read_source: hand back the media address this
       fragment belongs at, so the miniport copies the payload straight out of
       the batch output buffer into media when it settles the ack. The app skips
       both its staging copy and the deferred commit. AK_STATUS_NOT_SUPPORTED
       means the fragment has to go through stage_write (media cannot expose a
       writable address, a staged overlay covers the range, or a read source
       lease is out). Every success holds the range against new read leases
       until release_write_targets drops the count once the post carrying the
       acks has completed. */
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
    UINT32 TargetId;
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
    UINT32 ScsiVersionBe;
    AK_STATUS LastError;
} AK_SESSION_STATE;

typedef struct AK_DISK_STATE {
    AK_LIFECYCLE_STATE Lifecycle;
    UINT32 TargetId;
    UINT64 DiskRuntimeId;
    BOOLEAN ReadWorkersRunning;
    BOOLEAN WriteWorkersRunning;
    AK_STATUS LastError;
} AK_DISK_STATE;

/* 只读诊断：盘当前停在哪一个“本应完成的等待”里。数值稳定，不随版本重排；
   宿主只用于观察/记录，不能据此驱动恢复、重试或拆除决策。 */
typedef enum AK_DISK_WAIT_STAGE {
    AkDiskWaitStageIdle = 0,
    /* AkRemoveDisk 的 REMOVE_DISK 退避重试循环。 */
    AkDiskWaitStageRemoveDiskRetry = 1,
    /* 停机第一次 join 全部 worker（debug 有预算，release 无限等待）。 */
    AkDiskWaitStageStopWorkersJoin = 2,
    /* debug 停机超预算后关闭宿主回调闸门，等待已进入的回调返回。 */
    AkDiskWaitStageHostCallbackDrain = 3,
    /* 宿主回调清空后的第二次 join。 */
    AkDiskWaitStageStopWorkersRejoin = 4,
    /* 会话级 RemoveAllDisks / 会话销毁正在逐盘 teardown。 */
    AkDiskWaitStageSessionSweep = 5,
    /* AkRemoveDisk 或会话清扫进入单盘 teardown。 */
    AkDiskWaitStageTeardown = 6
} AK_DISK_WAIT_STAGE;

/* 一次非阻塞快照。字段是分别原子读取的，跨字段不保证属于同一瞬间；
   Generation 变化表示等待阶段发生过切换，可用来判断快照是否仍然连贯。 */
typedef struct AK_DISK_WAIT_STATE {
    AK_DISK_WAIT_STAGE Stage;
    UINT32 TargetId;
    UINT32 Generation;
    /* 当前阶段开始时的 GetTickCount64()，单位毫秒。Idle 时保留上次值。 */
    UINT64 StageStartTick;
    /* 查询时计算的 Stage 已持续时间，单位毫秒；Idle 时为 0。 */
    UINT64 StageElapsedMs;
    /* 已登记、尚未返回的宿主回调数（包含归还类回调）。 */
    UINT32 HostCallbacksActive;
    /* 进入停机 join 时仍然存活的 worker 线程数，以及其中尚未 join 的数。 */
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
    UINT32 ScsiVersionBe;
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
    UINT64 FinalWriteCommitted;
    UINT64 FinalWriteRejected;
} AK_DISK_STATS;

/* 打开会话。成功时 *out_session 是新的 opaque 会话句柄。 */
AK_API AK_STATUS AK_CALL AkOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session);

/* 关闭会话。第一个进入的调用者是 close owner：它 sweep 所有盘、retire 会话
   句柄，然后等待所有外部会话 pin 与盘 entry 引用归还，最后释放会话。
   已关闭/未知句柄直接返回（幂等）。并发 close 的其他调用者可能在实际销毁
   完成前返回；宿主应只有一个 close owner。 */
AK_API VOID AK_CALL AkClose(
    AK_SESSION* session);

/* 会话级 REMOVE_ALL + 本地 sweep。入口 lookup+pin 会话句柄；失效句柄返回
   AK_STATUS_NOT_FOUND。 */
AK_API AK_STATUS AK_CALL AkRemoveAllDisks(
    AK_SESSION* session);

/* 会话状态/统计快照。入口 lookup+pin；失效句柄返回 AK_STATUS_NOT_FOUND。 */
AK_API AK_STATUS AK_CALL AkQuerySessionState(
    AK_SESSION* session,
    AK_SESSION_STATE* out_state);

AK_API AK_STATUS AK_CALL AkQuerySessionStats(
    AK_SESSION* session,
    AK_SESSION_STATS* out_stats);

AK_API AK_STATUS AK_CALL AkQueryComponentVersions(
    AK_COMPONENT_VERSIONS* out_versions);

/* response / session notice 消费入口。入口 lookup+pin 会话句柄；失效句柄
   返回 AK_STATUS_NOT_FOUND，宿主消费线程应据此退出。AkClose 会 SetEvent 唤醒
   正在等待的消费线程，并在它们归还 pin 后才销毁队列。 */
AK_API AK_STATUS AK_CALL AkWaitResponse(
    AK_SESSION* session,
    DWORD timeout_ms,
    AK_RESPONSE* out_response);

AK_API AK_STATUS AK_CALL AkPollResponse(
    AK_SESSION* session,
    AK_RESPONSE* out_response);

AK_API AK_STATUS AK_CALL AkWaitSessionNotice(
    AK_SESSION* session,
    DWORD timeout_ms,
    AK_SESSION_NOTICE* out_notice);

AK_API AK_STATUS AK_CALL AkPollSessionNotice(
    AK_SESSION* session,
    AK_SESSION_NOTICE* out_notice);

/* 建盘。成功时 *out_disk 是新的 opaque 句柄；失败时 *out_disk = NULL。
   失败路径会在返回前释放盘对象，不会留下任何可 lookup 的句柄。 */
AK_API AK_STATUS AK_CALL AkCreateDisk(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk);

/* 删除盘。成功返回即该句柄已 retire：再次使用（包括重复 remove）一律
   AK_STATUS_NOT_FOUND。并发 remove 时，拆除权已经在另一个调用者手里
   （盘处于 Removing/Closed）返回 AK_STATUS_DEVICE_BUSY；此时句柄仍有效，
   但不要按成功重试同一个句柄。NULL 返回 AK_STATUS_INVALID_PARAMETER。 */
AK_API AK_STATUS AK_CALL AkRemoveDisk(
    AK_DISK* disk);

/* 通知底层内容已变化。入口先 lookup+pin；句柄失效返回
   AK_STATUS_NOT_FOUND。 */
AK_API AK_STATUS AK_CALL AkNotifyDiskDataChanged(
    AK_DISK* disk);

/* 回送 StopPending 的接管结果。attempt 必须来自对应 AK_DISK_EVENT.Flags；
   驱动只接受当前等待编号的 ack。status 为 0 表示接管成功。句柄失效返回
   AK_STATUS_NOT_FOUND；调用失败不会让句柄失效。 */
AK_API AK_STATUS AK_CALL AkReportStagingAdopted(
    AK_DISK* disk,
    INT32 status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt);

/* 只读快照。入口先 lookup+pin，句柄失效返回 AK_STATUS_NOT_FOUND；
   remove 进行中（尚未 retire）可以正常读到 Removing/Closed 状态。 */
AK_API AK_STATUS AK_CALL AkQueryDiskState(
    AK_DISK* disk,
    AK_DISK_STATE* out_state);

AK_API AK_STATUS AK_CALL AkQueryDiskStats(
    AK_DISK* disk,
    AK_DISK_STATS* out_stats);

/* 只读诊断查询：非阻塞快照该盘当前等待阶段与相关计数。入口先 lookup+pin
   句柄，整个快照期间对象都由 pin 保活；句柄已失效（remove 成功、会话
   sweep/close 已 retire）时返回 AK_STATUS_NOT_FOUND，从不解引用旧值。
   取共享锁失败（teardown 正持锁）时返回 AK_STATUS_DEVICE_NOT_READY；
   teardown 已置 Closed 但尚未 retire 的窗口里照常返回阶段，便于观察卡住的
   join。本函数不取会话 LifecycleLock，不会排在拆除门后面。
   不得用于驱动恢复流程。 */
AK_API AK_STATUS AK_CALL AkQueryDiskWaitState(
    AK_DISK* disk,
    AK_DISK_WAIT_STATE* out_state);

#ifdef __cplusplus
}
#endif
