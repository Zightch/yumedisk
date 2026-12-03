#pragma once

#include "..\core\defs.h"

typedef struct _CTRL_ASYNC_SLOT_REQUEST {
    LIST_ENTRY PoolLink;
    PCTRL_TRANSPORT_RUNTIME Runtime;
    PCTRL_FILE_CONTEXT SessionContext;
    WDFREQUEST Request;
    UINT32 Command;
    UINT64 SlotId;
    UINT32 TargetId;
    UINT32 SlotType;
    PUCHAR DirectBuffer;
    size_t DirectBufferSize;
    PUCHAR MessageBuffer;
    ULONG MessageBufferSize;
    /* TRUE while PoolLink sits in the active list. The close path moves the
       entry out under ActiveListLock and clears the flag, so a racing normal
       release never removes the same node twice. */
    BOOLEAN ActiveListed;
    /* Handshake with the completion callback of the control endpoint:
       0 = the submit path owns the object and is still inside submit(); the
           callback may record its result but must not complete or pool it;
       1 = the submit path returned STATUS_PENDING and transferred ownership to
           the callback;
       2 = the callback ran first, left its result in CompletionStatus, and
           left the completion to the submit path;
       3 = the single completion owner chosen by InterlockedCompareExchange.
       A slot is returned to the pool only after submit() has returned: either
       by the submit path itself, or by the callback after it observed state 1.
       The 0 → 2 and 0 → 1 CASes therefore elect exactly one last owner. */
    volatile LONG CompletionState;
    /* Token the miniport is holding for this submission, 0 while there is none.
       The callback claims it, so a repeat or a late call finds nothing to claim. */
    volatile LONG64 ActiveToken;
    NTSTATUS CompletionStatus;
} CTRL_ASYNC_SLOT_REQUEST, *PCTRL_ASYNC_SLOT_REQUEST;

typedef struct _CTRL_SYNC_COMMAND_BUFFER {
    LIST_ENTRY PoolLink;
    PCTRL_TRANSPORT_RUNTIME Runtime;
    HANDLE EventHandle;
    PUCHAR IoctlBuffer;
    ULONG IoctlBufferSize;
    /* Owns the IO_STATUS_BLOCK handed to the possibly-pending IRP. It lives in
       this pooled object (and in the abandoned object, which is never freed)
       because the I/O manager writes it when the IRP completes, which may be
       after the waiter has timed out. */
    IO_STATUS_BLOCK IoStatus;
} CTRL_SYNC_COMMAND_BUFFER, *PCTRL_SYNC_COMMAND_BUFFER;

NTSTATUS
ControlTransportRuntimeStart(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFFILEOBJECT FileObject
);

VOID
ControlTransportRuntimeBeginClose(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* 停止 runtime。TimeoutMs 是 debug 阶段的检测窗口；release 传
   CTRL_WAIT_INFINITE_MS。活动请求归零后释放池、锁和 runtime；debug 超时由
   fault 路径 bugcheck，release 没有超时路径。 */
VOID
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

NTSTATUS
ControlTransportRuntimeAcquireSlotRequest(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG MessageBufferSize,
    _Outptr_ PCTRL_ASYNC_SLOT_REQUEST* SlotRequest
);

VOID
ControlTransportRuntimeReleaseSlotRequest(
    _Inout_opt_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
);

/* Hand out the token for one slot submission. The counter is per runtime and
   monotonic, so a token that has been consumed is never handed out again. */
UINT64
ControlTransportRuntimeNextToken(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

NTSTATUS
ControlTransportRuntimeAcquireSyncCommandBuffer(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG IoctlBufferSize,
    _Outptr_ PCTRL_SYNC_COMMAND_BUFFER* CommandBuffer
);

VOID
ControlTransportRuntimeReleaseSyncCommandBuffer(
    _Inout_opt_ PCTRL_SYNC_COMMAND_BUFFER CommandBuffer
);

/* 同步命令超时后使用：IRP 可能仍会写入 IoctlBuffer 和对象内的 IoStatus，因此
   不回池、不释放缓冲区，也不释放这个对象，只关闭事件句柄、丢弃引用并扣活动
   计数。泄漏是有界的：每个超时命令泄漏一次。 */
VOID
ControlTransportRuntimeAbandonSyncCommandBuffer(
    _Inout_opt_ PCTRL_SYNC_COMMAND_BUFFER CommandBuffer
);
