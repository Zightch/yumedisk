#pragma once

#include "common/internal.h"
#include "event/event.h"

/* 公开入口：session 参数是 AkOpen 返回的 opaque 句柄，不是可解引用指针。
   实现内部先 lookup+pin；失效句柄返回 AK_STATUS_NOT_FOUND。 */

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

/* 把 entry 挂进会话盘链表。调用方必须持有 session->LifecycleLock 共享门
   （建盘路径），链表本身由 session->Lock 保护。 */
AK_STATUS AkSessionRegisterDiskEntry(
    AK_SESSION* session,
    struct AK_DISK_ENTRY* entry,
    UINT64* out_runtime_id);

/* 从会话盘链表摘除 entry；不在链表里时为空操作。调用方必须持有
   session->LifecycleLock（共享或独占）；链表本身由 session->Lock 保护。 */
void AkSessionUnregisterDiskEntry(
    AK_SESSION* session,
    struct AK_DISK_ENTRY* entry);
