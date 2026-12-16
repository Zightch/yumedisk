#pragma once

#include "session/session.h"
#include "data/probe.h"

typedef struct AK_READ_WORKER AK_READ_WORKER;
typedef struct AK_WRITE_WORKER AK_WRITE_WORKER;
typedef struct AK_WRITE_EVENT AK_WRITE_EVENT;

/* 仅对最近一段已关闭的 EventId 去重。仍有活动分片的事件保留在表中。 */
#define AK_WRITE_EVENT_TOMBSTONE_MAX 64u

typedef struct AK_DISK_COUNTERS {
    volatile LONG64 ReadSlotPosts;
    volatile LONG64 ReadSlotCompletions;  /* 按批，包含空批 */
    volatile LONG64 WriteSlotPosts;
    volatile LONG64 WriteSlotCompletions; /* 按已处理的槽 */
} AK_DISK_COUNTERS;

typedef struct AK_BATCH_TUNING {
    volatile LONG Active;
    volatile LONG64 FlushTick;
    volatile LONG64 GrowTick;
} AK_BATCH_TUNING;

typedef struct AK_DISK {
    AK_OBJECT_HEADER Header;
    /* 注册后身份不再变化。句柄表决定可见性，盘引用同时保活会话。 */
    AK_DISK_HANDLE Handle;
    AK_SESSION* Session;
    AK_DISK_PARAMS Params;
    AK_DISK_OPS Ops;
    void* DiskCtx;
    UINT64 DiskRuntimeId;

    volatile LONG Lifecycle;
    volatile LONG StopRequested;
    volatile AK_STATUS LastError;
    HANDLE StopEvent;
    HANDLE StartEvent;

    /* 建盘发布锁：置 Running、写 *out_disk、入队 DiskOnline 与交付 Starting
       期间缓存的事件在同一个临界区。事件线程拿同一把锁决定缓存还是直接
       交付，所以句柄写入前不会交付，写入后到达的事件也不会漏掉。 */
    SRWLOCK PublishLock;
    /* 每盘只留最新的弹出请求和首条移除通知，EventKind 为零表示空。 */
    YUMEDISK_DISK_EVENT PendingStop;
    YUMEDISK_DISK_EVENT PendingRemoval;

    /* 普通回调关门后拒绝进入。资源归还、写终态和最后的 DeviceRemoved
       必须执行，也计入 ActiveCallbacks。 */
    SRWLOCK GateLock;
    CONDITION_VARIABLE GateCond;
    BOOLEAN GateClosed; /* 只在 GateLock 内访问 */
    volatile LONG ActiveCallbacks;

    AK_READ_WORKER* ReadWorkers;
    /* StopRequest may inspect completion state after join. Keep the write
       worker array until the last disk reference is released. */
    AK_WRITE_WORKER* WriteWorkers;
    AK_BATCH_TUNING ReadBatch;
    AK_BATCH_TUNING WriteBatch;
    AK_DISK_COUNTERS Stats;

    /* 表锁保护事件准入和终态，分片引用保活到宿主回调返回。 */
    SRWLOCK WriteEventLock;
    AK_WRITE_EVENT* WriteEvents;
    /* 环形记录拒绝晚到的分片和重复终态，满了覆盖最旧的。 */
    UINT64 WriteClosedIds[AK_WRITE_EVENT_TOMBSTONE_MAX];
    UINT32 WriteClosedIdNext;
    UINT32 WriteClosedIdCount;

    /* StopRequest 交给上层之前的顺序栅栏：先让写 worker 处理完已经完成、可能
       带 closed 的批结果，再回调 on_event。事件线程发代次并等每个 worker 在
       一轮结果处理之后应答。 */
    HANDLE WriteDrainEvent;
    HANDLE WriteDrainDone;
    volatile LONG WriteDrainGeneration;

    AK_WRITE_PROBE WriteProbe;

    SRWLOCK WaitLock;
    CONDITION_VARIABLE TeardownDone;
    AK_DISK_WAIT_STATE WaitState;
} AK_DISK;

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK_HANDLE* out_disk);

AK_STATUS AkDiskRemove(
    AK_DISK* disk);

void AkDiskHandleDeviceRemoved(
    AK_DISK* disk,
    const AK_DISK_EVENT* event_record);

void AkDiskTeardownSession(
    AK_DISK* disk);

BOOLEAN AkDiskWaitForWorkerStart(
    AK_DISK* disk,
    HANDLE* file,
    UINT64* session_id);

void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status);

void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status);

/* Gate */
void AkDiskGateInitialize(
    AK_DISK* disk);

BOOLEAN AkDiskGateEnter(
    AK_DISK* disk);

void AkDiskGateEnterMustRun(
    AK_DISK* disk);

void AkDiskGateLeave(
    AK_DISK* disk);

void AkDiskGateClose(
    AK_DISK* disk);

void AkDiskGateWaitEmpty(
    AK_DISK* disk);

UINT32 AkDiskGateActive(
    AK_DISK* disk);
