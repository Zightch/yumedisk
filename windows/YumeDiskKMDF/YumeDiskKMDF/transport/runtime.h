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
    /* Owns the IO_STATUS_BLOCK handed to the possibly-pending IRP. The I/O
       manager writes it when the IRP completes, so it lives in this pooled
       object rather than on the caller's stack. */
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

/* 停止 runtime：活动请求归零后释放池、锁和 runtime。没有截止时间。 */
VOID
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context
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
