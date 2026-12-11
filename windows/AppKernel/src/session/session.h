#pragma once

#include "common/internal.h"
#include "handle/handle.h"
#include "pool/queue.h"
#include "protocol/protocol.h"

typedef struct AK_DISK AK_DISK;

typedef struct AK_SESSION {
    AK_OBJECT_HEADER Header;
    AK_SESSION_HANDLE Handle;
    volatile LONG Lifecycle;
    SRWLOCK LifecycleLock;

    SRWLOCK SnapshotLock;
    UINT64 SessionId;
    volatile LONG TransportReady;
    volatile LONG HeartbeatRunning;
    AK_STATUS LastError;
    UINT32 KmdfVersionBe;
    UINT32 ScsiVersionBe;

    HANDLE ControlFile;
    SRWLOCK TransportLock;
    HANDLE StopEvent;
    volatile LONG Stopping;
    AK_HANDLE_TABLE* HandleTable;

    HANDLE HeartbeatThread;
    HANDLE EventThread;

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

AK_STATUS AkSessionCreate(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session);

void AkSessionDestroy(AK_OBJECT_HEADER* object);

void AkSessionRecordCommandFailure(
    AK_SESSION* session,
    AK_STATUS status);

void AkSessionRecordProtocolFailure(
    AK_SESSION* session,
    AK_STATUS status);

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

void AkSessionQueueNotice(
    AK_SESSION* session,
    const AK_SESSION_NOTICE* notice);

void AkSessionRemoveDisk(
    AK_SESSION* session,
    AK_DISK* disk);

AK_DISK* AkSessionFindDiskByTarget(
    AK_SESSION* session,
    UINT32 target_id);

AK_STATUS AkSessionSnapshotDisksInto(
    AK_SESSION* session,
    AK_DISK** disks,
    UINT32 capacity,
    UINT32* out_count);

UINT32 AkSessionDiskCount(
    AK_SESSION* session);

AK_STATUS AkSessionSendRemoveAll(
    AK_SESSION* session,
    ULONG flags,
    BOOLEAN terminal_when_unavailable);

/* Returns TRUE when this call is the close owner. It stops heartbeat and the
   event thread, sends REMOVE_ALL|CLOSE and sweeps every disk. The caller then
   retires the session handle, calls AkSessionMarkClosed, and releases its pin. */
BOOLEAN AkSessionBeginClose(
    AK_SESSION* session);

void AkSessionMarkClosed(
    AK_SESSION* session);

DWORD WINAPI AkSessionHeartbeatThreadProc(
    LPVOID context);
