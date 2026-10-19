#include "slot.h"

#include "..\..\session\session.h"
#include "..\runtime.h"

static
NTSTATUS
ControlCompleteAsyncSlotRequest(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest,
    _In_ NTSTATUS Status
)
{
    ULONG_PTR completionInformation;

    completionInformation = 0;
    if (NT_SUCCESS(Status)) {
        if (AsyncRequest->Command == YumeDiskCommandReadBatch ||
            AsyncRequest->Command == YumeDiskCommandWriteBatch) {
            /* The batch result (RESULT and the slots behind it) is written into
               the output buffer itself, so the app never looks at the
               information value; report the buffer size for symmetry with the
               other slot commands. */
            completionInformation = AsyncRequest->DirectBufferSize;
        } else if (AsyncRequest->Command == YumeDiskCommandSubmitEventSlot) {
            if (AsyncRequest->DirectBuffer != NULL &&
                AsyncRequest->DirectBufferSize >= sizeof(YUMEDISK_DISK_EVENT)) {
                completionInformation = sizeof(YUMEDISK_DISK_EVENT);
            } else {
                Status = STATUS_DEVICE_PROTOCOL_ERROR;
            }
        } else if (AsyncRequest->SlotType == YumeDiskSlotTypeWrite) {
            if (AsyncRequest->DirectBuffer != NULL &&
                AsyncRequest->DirectBufferSize >= YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
                PYUMEDISK_WRITE_SLOT_HEADER writeHeader;

                writeHeader = (PYUMEDISK_WRITE_SLOT_HEADER)AsyncRequest->DirectBuffer;
                if ((size_t)writeHeader->DataLength <=
                    (AsyncRequest->DirectBufferSize - YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) {
                    completionInformation = YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + writeHeader->DataLength;
                } else {
                    Status = STATUS_DEVICE_PROTOCOL_ERROR;
                }
            } else {
                Status = STATUS_DEVICE_PROTOCOL_ERROR;
            }
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
    }

    WdfRequestCompleteWithInformation(AsyncRequest->Request, Status, completionInformation);
    ControlSessionReleaseSlot(AsyncRequest->SessionContext);
    return Status;
}

/* Completion callback of the direct control endpoint. CompletionContext is the
   request that named itself when it submitted, so the callback always speaks for
   the submission it was given rather than for the session as a whole. The
   miniport runs it from whichever context settles the slot, up to DISPATCH_LEVEL,
   so it must not take a WDF wait lock or touch anything pageable.

   Claiming ActiveToken is what makes a repeat or a late call harmless: it matches
   only while this object is waiting for exactly this submission, and the claim
   clears it, so a second call for the same token finds nothing. */
_Function_class_(YUMEDISK_CONTROL_COMPLETE_ROUTINE)
VOID
ControlCompleteDirectSlot(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ NTSTATUS Status
)
{
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    PCTRL_FILE_CONTEXT context;
    UINT64 completionTick;
    LONG ownerState;

    asyncRequest = (PCTRL_ASYNC_SLOT_REQUEST)(ULONG_PTR)CompletionContext;
    if (asyncRequest == NULL) {
        return;
    }

    if ((UINT64)InterlockedCompareExchange64(
            &asyncRequest->ActiveToken,
            0,
            (LONG64)Token) != Token) {
        return;
    }

    context = asyncRequest->SessionContext;
    completionTick = ControlProbeQueryTicks();
    asyncRequest->CompletionStatus = Status;
    ownerState = InterlockedCompareExchange(&asyncRequest->CompletionState, 2, 0);
    if (ownerState == 1) {
        UINT64 probeTick;
        UINT64 probeCompleteTicks;
        UINT64 probeReleaseTicks;

        /* Temporary measurement: borrow the two unused PathProbe slots to
           split WdfRequestComplete from the slot-request release (AppKernel
           prints them as submit_q_us / irp_prep_us over Samples). */
        probeTick = ControlProbeQueryTicks();
        (VOID)ControlCompleteAsyncSlotRequest(asyncRequest, Status);
        probeCompleteTicks = ControlProbeQueryTicks() - probeTick;
        probeTick = ControlProbeQueryTicks();
        ControlTransportRuntimeReleaseSlotRequest(asyncRequest);
        probeReleaseTicks = ControlProbeQueryTicks() - probeTick;

        if (context != NULL) {
            InterlockedAdd64(&context->PathProbe.SubmitQueueTicks, (LONG64)probeCompleteTicks);
            InterlockedAdd64(&context->PathProbe.IrpPrepTicks, (LONG64)probeReleaseTicks);
        }
    }

    if (context != NULL) {
        InterlockedAdd64(
            &context->PathProbe.CompletionTicks,
            (LONG64)(ControlProbeQueryTicks() - completionTick));
    }
}

/* Hand one prepared slot message to the miniport through the direct control
   endpoint. Both proxy functions below end here, so the handshake that lets the
   miniport complete inline lives in one place: CompletionState == 1 means this
   call owns the request and waits for the callback, == 2 means the callback ran
   first and left the request here. Anything but STATUS_PENDING means the token
   was not kept, so no callback is coming and the request is settled here.

   The call also names the request as the completion context, because a slot can
   be settled long after this call returns and the callback then has nothing but
   the context and the token to find the submission it belongs to. */
static
NTSTATUS
ControlSubmitSlotMessage(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest
)
{
    PCTRL_FILE_CONTEXT context;
    PYUMEDISK_CONTROL_SUBMIT_ROUTINE submit;
    UINT64 token;
    NTSTATUS status;
    LONG ownerState;
    UINT64 callTick;

    context = AsyncRequest->SessionContext;
    submit = (PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)context->ControlSubmitRoutine;
    token = ControlTransportRuntimeNextToken(context);
    if (submit == NULL || token == 0ull) {
        (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, STATUS_DEVICE_NOT_READY);
        ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
        return STATUS_SUCCESS;
    }

    AsyncRequest->CompletionState = 0;
    AsyncRequest->CompletionStatus = STATUS_UNSUCCESSFUL;
    (VOID)InterlockedExchange64(&AsyncRequest->ActiveToken, (LONG64)token);

    callTick = ControlProbeQueryTicks();
    status = submit(
        context->ControlMiniportContext,
        (UINT64)(ULONG_PTR)AsyncRequest,
        (PYUMEDISK_MESSAGE)AsyncRequest->MessageBuffer,
        AsyncRequest->MessageBufferSize,
        token);
    InterlockedAdd64(
        &context->PathProbe.CallDriverTicks,
        (LONG64)(ControlProbeQueryTicks() - callTick));
    InterlockedIncrement64(&context->PathProbe.SlotSamples);

    ownerState = InterlockedCompareExchange(&AsyncRequest->CompletionState, 1, 0);
    if (ownerState == 2) {
        (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, AsyncRequest->CompletionStatus);
        ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
        return STATUS_SUCCESS;
    }

    if (status == STATUS_PENDING) {
        return STATUS_PENDING;
    }

    (VOID)InterlockedExchange64(&AsyncRequest->ActiveToken, 0);
    (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, status);
    ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlTryReservePendingEventSlot(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ UINT32 TargetId,
    _In_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    NTSTATUS status;

    if (Context == NULL ||
        SlotRequest == NULL ||
        Context->PendingEventSlotLock == NULL ||
        TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    status = STATUS_SUCCESS;
    WdfSpinLockAcquire(Context->PendingEventSlotLock);
    if (Context->PendingEventSlots[TargetId] != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Context->PendingEventSlots[TargetId] = SlotRequest;
    }
    WdfSpinLockRelease(Context->PendingEventSlotLock);

    return status;
}

/* Slot commands share one pool of async requests, and a pooled request is only
   handed out again while its message buffer can still carry the message, so
   every object in the pool is sized by the largest slot message instead of by
   the command that happened to create it: a write slot carries its descriptor,
   a read batch carries the largest request body of them all. */
static
ULONG
ControlSlotMessageBufferSizeMax(
    VOID
)
{
    ULONG payloadSize;

    payloadSize = (ULONG)YUMEDISK_SUBMIT_SLOT_SIZE();
    if ((ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_SIZE() > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();
    }

    if ((ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS) > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS);
    }

    if ((ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS) > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS);
    }

    return (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadSize);
}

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
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG payloadSize;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_SUBMIT_SLOT submitSlot;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        SlotId == 0 ||
        (SlotType != YumeDiskSlotTypeRead && SlotType != YumeDiskSlotTypeWrite)) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadSize = (ULONG)YUMEDISK_SUBMIT_SLOT_SIZE();
    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + payloadSize;

    /* The pool object is sized by the pool's largest slot message, not by this
       command's message. */
    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandSubmitSlot;
    asyncRequest->SlotId = SlotId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = SlotType;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandSubmitSlot;
    message->Header.SessionId = SessionId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = payloadSize;

    submitSlot = (PYUMEDISK_SUBMIT_SLOT)message->Payload;
    submitSlot->Slot.SessionId = SessionId;
    submitSlot->Slot.SlotId = SlotId;
    submitSlot->Slot.SlotType = SlotType;
    submitSlot->Slot.TargetId = TargetId;
    submitSlot->Slot.KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    submitSlot->Slot.Capacity = (UINT32)DirectBufferSize;
    submitSlot->Slot.Flags = YumeDiskSlotFlagNone;

    return ControlSubmitSlotMessage(asyncRequest);
}

/* The app builds the batch body ([YUMEDISK_READ_BATCH][acks]) in its own input
   buffer and leaves KernelVa/Capacity zero, because only the proxy knows where
   the direct output buffer actually lives. Everything else travels verbatim:
   the acks name events the miniport settles, the slots are the next round. */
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
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG payloadSize;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_READ_BATCH batch;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        Batch == NULL ||
        Batch->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS ||
        Batch->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS ||
        (Batch->SlotCount != 0 && TxId == 0ull)) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadSize = (ULONG)YUMEDISK_READ_BATCH_SIZE(Batch->AckCount);
    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + payloadSize;

    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandReadBatch;
    asyncRequest->SlotId = TxId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = YumeDiskSlotTypeRead;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandReadBatch;
    message->Header.SessionId = SessionId;
    message->Header.TxId = TxId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = payloadSize;

    batch = (PYUMEDISK_READ_BATCH)message->Payload;
    RtlCopyMemory(batch, Batch, payloadSize);
    batch->KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    batch->Capacity = (UINT32)DirectBufferSize;

    return ControlSubmitSlotMessage(asyncRequest);
}

/* The app builds the batch body ([YUMEDISK_WRITE_BATCH] plus its piggybacked
   acks) in its own input buffer and leaves KernelVa/Capacity zero, because only
   the proxy knows where the direct output buffer actually lives. Everything
   else travels verbatim: the slots are written straight into that buffer by the
   miniport. */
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
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_WRITE_BATCH batch;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        Batch == NULL ||
        Batch->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS ||
        Batch->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS ||
        PayloadLength != (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(Batch->AckCount) ||
        (Batch->SlotCount != 0 &&
         (Batch->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE ||
          TxId == 0ull))) {
        return STATUS_INVALID_PARAMETER;
    }

    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + PayloadLength;

    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandWriteBatch;
    asyncRequest->SlotId = TxId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = YumeDiskSlotTypeWrite;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandWriteBatch;
    message->Header.SessionId = SessionId;
    message->Header.TxId = TxId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = PayloadLength;

    batch = (PYUMEDISK_WRITE_BATCH)message->Payload;
    RtlCopyMemory(batch, Batch, PayloadLength);
    batch->KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    batch->Capacity = (UINT32)DirectBufferSize;

    return ControlSubmitSlotMessage(asyncRequest);
}

NTSTATUS
ControlProxySubmitEventSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_SUBMIT_EVENT_SLOT submitEventSlot;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Context->PendingEventSlotLock == NULL ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        DirectBufferSize < sizeof(YUMEDISK_DISK_EVENT) ||
        SlotId == 0 ||
        TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();

    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandSubmitEventSlot;
    asyncRequest->SlotId = SlotId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = YumeDiskSlotTypeInvalid;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    status = ControlTryReservePendingEventSlot(Context, TargetId, asyncRequest);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeReleaseSlotRequest(asyncRequest);
        return status;
    }

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandSubmitEventSlot;
    message->Header.SessionId = SessionId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();

    submitEventSlot = (PYUMEDISK_SUBMIT_EVENT_SLOT)message->Payload;
    submitEventSlot->Slot.SessionId = SessionId;
    submitEventSlot->Slot.SlotId = SlotId;
    submitEventSlot->Slot.TargetId = TargetId;
    submitEventSlot->Slot.Reserved0 = 0u;
    submitEventSlot->Slot.KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    submitEventSlot->Slot.Capacity = (UINT32)DirectBufferSize;
    submitEventSlot->Slot.Flags = YumeDiskSlotFlagNone;

    return ControlSubmitSlotMessage(asyncRequest);
}
