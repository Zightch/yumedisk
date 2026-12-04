#pragma once

#include "common/internal.h"
#include "event/event.h"

AK_STATUS AkSessionOpen(
    const AK_OPEN_PARAMS* params,
    AK_SESSION** out_session);

void AkSessionClose(
    AK_SESSION* session);

AK_STATUS AkSessionRemoveAllDisks(
    AK_SESSION* session);

AK_STATUS AkSessionQueryState(
    AK_SESSION* session,
    AK_SESSION_STATE* out_state);

AK_STATUS AkSessionQueryStats(
    AK_SESSION* session,
    AK_SESSION_STATS* out_stats);

AK_STATUS AkSessionAcquireTransport(
    AK_SESSION* session,
    HANDLE* out_control_file,
    UINT64* out_session_id);

/* 会话是否仍能接受控制命令：transport 可用且没有进入 Closing/Closed。
   拆盘重试用它判断“再试也不会成功，按 target 不可达收口”。 */
BOOLEAN AkSessionIsTransportAvailable(
    AK_SESSION* session);

UINT64 AkSessionAllocateTxId(
    AK_SESSION* session);

AK_STATUS AkSessionRegisterDisk(
    AK_SESSION* session,
    AK_DISK* disk,
    UINT64* out_runtime_id);

BOOLEAN AkSessionIsDiskRegistered(
    AK_SESSION* session,
    const AK_DISK* disk);

void AkSessionUnregisterDisk(
    AK_SESSION* session,
    AK_DISK* disk);
