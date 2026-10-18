#pragma once

#include "..\core\defs.h"

NTSTATUS
ControlOpenMiniportHandle(
    _Out_ HANDLE* Handle,
    _Out_opt_ PFILE_OBJECT* FileObject,
    _Out_opt_ PDEVICE_OBJECT* DeviceObject
);

NTSTATUS
ControlAttachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

VOID
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

NTSTATUS
ControlProxyCommand(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
);

NTSTATUS
ControlProxySubmitSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ UINT32 SlotType,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
);

/* Synchronous direct call: the miniport runs the command on this thread and
   never defers it, so the caller gets the finished message back before this
   returns. Used by commands that do not own a slot (write acks). */
NTSTATUS
ControlSubmitSyncMessage(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _Out_ ULONG* BytesReturned
);

/* One read worker round trip: Batch is the request body as the app built it
   ([YUMEDISK_READ_BATCH][acks]) with KernelVa/Capacity still zero; the proxy
   fills those in from the direct output buffer before the message is sent. A
   batch with SlotCount == 0 is a flush and settles inline. */
NTSTATUS
ControlProxyReadBatchAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 TxId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize,
    _In_ const YUMEDISK_READ_BATCH* Batch
);

NTSTATUS
ControlProxySubmitEventSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
);

VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

VOID
ControlSendSessionCleanup(
    _In_ PCTRL_FILE_CONTEXT Context
);
