#pragma once

#include "common/internal.h"
#include "handle/handle.h"
#include "pool/queue.h"
#include "protocol/protocol.h"

typedef struct AK_DISK AK_DISK;

typedef struct AK_SESSION {
    AK_OBJECT_HEADER Header;
    volatile LONG Lifecycle;
    SRWLOCK LifecycleLock;
    CONDITION_VARIABLE LifecycleCondition;
    BOOLEAN ReferencesDrained;

    /* 线程启动前完成赋值。工作线程退出且最后一个引用归还后才关闭 ControlFile。 */
    HANDLE ControlFile;
    UINT64 SessionId;
    UINT32 KmdfVersionBe;
    UINT32 KmdfMaxDisks;
    AK_HANDLE_TABLE* DiskHandles;

    volatile LONG TransportReady;
    volatile LONG HeartbeatRunning;
    volatile AK_STATUS LastError;

    /* Closing 先关闭准入并通知后台线程，再等在途建盘回滚。 */
    HANDLE StopEvent;
    volatile LONG Stopping;
    HANDLE HeartbeatThread;
    HANDLE EventThread;
    AK_MESSAGE_BUFFER EventRequest;
    AK_ASYNC_IO EventIo;

    SRWLOCK DisksLock;
    AK_DISK* Disks[AK_MAX_DISKS];
    UINT32 DiskCount;

    AK_RESPONSE_QUEUE Responses;
    AK_NOTICE_QUEUE Notices;

    volatile LONG64 NextTxId;
    volatile LONG64 HeartbeatSent;
    volatile LONG64 CommandFailures;
    volatile LONG64 ProtocolFailures;

    AK_LOG_FN LogFn;
    void* LogCtx;
} AK_SESSION;

AK_STATUS AkSessionOpen(
    const AK_OPEN_PARAMS* params,
    AK_HANDLE_TABLE* sessions,
    AK_HANDLE_TABLE* disks,
    AK_SESSION_HANDLE* out_session);

/* Consumes the caller's reference, including on a concurrent close. */
void AkSessionClose(
    AK_SESSION* session,
    AK_HANDLE_TABLE* sessions,
    AK_SESSION_HANDLE handle);

void AkSessionRecordCommandFailure(
    AK_SESSION* session,
    AK_STATUS status);

void AkSessionRecordProtocolFailure(
    AK_SESSION* session,
    AK_STATUS status);

void AkSessionEventStarted(AK_SESSION* session, AK_STATUS status);

void AkSessionSetBroken(
    AK_SESSION* session,
    AK_STATUS status);

BOOLEAN AkSessionIsRunning(
    const AK_SESSION* session);

AK_STATUS AkSessionGetTransport(
    AK_SESSION* session,
    HANDLE* out_file,
    UINT64* out_session_id);

UINT64 AkSessionNextTxId(
    AK_SESSION* session);

void AkSessionQueueResponse(
    AK_SESSION* session,
    const AK_RESPONSE* response);

AK_STATUS AkSessionRegisterDisk(
    AK_SESSION* session,
    AK_DISK* disk);

void AkSessionRemoveDisk(
    AK_SESSION* session,
    AK_DISK* disk);

AK_DISK* AkSessionFindDiskByHandle(
    AK_SESSION* session,
    UINT32 disk_handle);

UINT32 AkSessionDiskCount(AK_SESSION* session);
AK_STATUS AkSessionRemoveAll(AK_SESSION* session);
