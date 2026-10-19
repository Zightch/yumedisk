#pragma once

#include "..\..\core\defs.h"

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

/* One write worker round trip: Batch is the request body as the app built it
   with KernelVa/Capacity still zero; the proxy fills those in from the direct
   output buffer before the message is sent. PayloadLength covers the header and
   the Batch->AckCount acks that follow it. SlotCount slots of SlotCapacity bytes
   each follow the result record in the output buffer. A batch with SlotCount ==
   0 is a flush and settles inline. */
NTSTATUS
ControlProxyWriteBatchAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 TxId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize,
    _In_ const YUMEDISK_WRITE_BATCH* Batch,
    _In_ ULONG PayloadLength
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

/* Completion callback the miniport attach path registers with the direct
   endpoint. Internal to the transport layer, but it crosses from miniport to
   the slot submission path, so it is declared here. */
_Function_class_(YUMEDISK_CONTROL_COMPLETE_ROUTINE)
VOID
ControlCompleteDirectSlot(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ NTSTATUS Status
);
