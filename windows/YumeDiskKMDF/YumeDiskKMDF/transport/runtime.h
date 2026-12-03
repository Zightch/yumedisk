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
    /* TRUE while PoolLink sits in the active list. The abandon path moves the
       entry out under ActiveListLock and clears the flag, so a racing normal
       release never removes the same node twice. */
    BOOLEAN ActiveListed;
    /* Handshake with the completion callback of the control endpoint:
       0 = the submit path owns the object and is still inside submit(); the
           callback may record its result but must not complete or pool it;
       1 = the submit path returned STATUS_PENDING and transferred ownership to
           the callback or the abandon path;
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

/* 停止 runtime。TimeoutMs 是本次调用可用的剩余关闭预算：活动请求在预算内
   归零时释放池、锁和 runtime 并返回 TRUE；预算用完则 abandon 剩余活动 slot
   （已交给 miniport 的请求保持 pending），保留 runtime 内存并返回 FALSE。 */
BOOLEAN
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

/* 关闭预算用完后使用：abandon 活动表里的 slot，runtime 指针置空但不释放
   内存。已交给 miniport 的请求（CompletionState == 1）只清 token、不完成
   WDFREQUEST，让输出缓冲随 IRP 一起有界泄漏；其余状态由提交路径收尾。 */
VOID
ControlTransportRuntimeAbandon(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* abandon 一个仍在活动表里的 slot。已经交给 miniport 的请求只清 token，
   WDFREQUEST 保持 pending；提交路径尚未交出所有权的请求不在这里完成。
   对象不还回池，之后也不再被这里引用。 */
VOID
ControlAbandonAsyncSlotRequest(
    _Inout_opt_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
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
