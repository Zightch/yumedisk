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
    /* Handshake with the completion callback of the control endpoint: 0 = the
       submitter still owns the request, 1 = the submitter returned STATUS_PENDING
       and the callback or the abandon path finishes it, 2 = the callback ran
       first and left the request to the submitter. 3 is the single completion
       owner chosen by InterlockedCompareExchange. */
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
   归零时释放池、锁和 runtime 并返回 TRUE；预算用完则完成剩余活动 slot、
   保留 runtime 内存并返回 FALSE。 */
BOOLEAN
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
);

/* 关闭预算用完后使用：完成活动表里的 slot，runtime 指针置空但不释放
   内存。miniport 可能还持有 owner 指针，这里只保证进程能继续退出。 */
VOID
ControlTransportRuntimeAbandon(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

/* 完成一个仍在活动表里的 slot：清 token、完成 WDFREQUEST、扣会话计数。
   由 abandoned 路径调用，之后对象不再还回池。 */
VOID
ControlForceCompleteAsyncSlotRequest(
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
