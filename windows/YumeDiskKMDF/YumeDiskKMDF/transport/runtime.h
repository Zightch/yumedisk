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
    /* Handshake with the completion callback of the control endpoint: 0 = the
       submitter still owns the request, 1 = the submitter kept it and waits for
       the callback, 2 = the callback ran first and left the request to the
       submitter. */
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

VOID
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context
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
