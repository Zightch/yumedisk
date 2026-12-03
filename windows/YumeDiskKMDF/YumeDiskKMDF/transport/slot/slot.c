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

/* 唯一的完成所有权。0 表示提交路径还持有对象（submit() 尚未返回）；2 表示
   回调先运行、把完成留给提交路径；1 表示提交路径已经带着 STATUS_PENDING
   返回，把对象交给回调或 abandon 路径收尾。三条路径都把目标状态抢成 3，
   只有一个能成功。 */
static
BOOLEAN
ControlTryClaimAsyncSlotCompletion(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest
)
{
    if (InterlockedCompareExchange(&AsyncRequest->CompletionState, 3, 0) == 0) {
        return TRUE;
    }
    if (InterlockedCompareExchange(&AsyncRequest->CompletionState, 3, 2) == 2) {
        return TRUE;
    }
    return InterlockedCompareExchange(&AsyncRequest->CompletionState, 3, 1) == 1;
}

/* 早退、force、回调和提交线程共用的收尾入口。认领成功的一方完成
   WDFREQUEST、扣会话计数，并在 ReturnToPool 为真时把对象还回池；认领失败
   的一方直接返回，不再完成请求、不再扣计数、不再释放对象。
   ReturnToPool 只允许由"此刻拥有对象的一方"传 TRUE：提交线程在 submit()
   返回之后，或回调在把 0 改成 2 的 CAS 输给 1 之后。 */
static
BOOLEAN
ControlSettleAsyncSlotRequest(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest,
    _In_ NTSTATUS Status,
    _In_ BOOLEAN ReturnToPool
)
{
    if (!ControlTryClaimAsyncSlotCompletion(AsyncRequest)) {
        return FALSE;
    }

    (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, Status);
    if (ReturnToPool) {
        ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
    }
    return TRUE;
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

    asyncRequest->CompletionStatus = Status;

    /* 所有权交接只由这一次 CAS 决定：
       0 → 2：提交线程还在 submit() 内，对象仍归它所有。回调只把结果留在
              CompletionStatus 并标记 2，绝不在这里完成请求、绝不回池；提交
              线程从 submit() 返回后会看到 2，用这个结果收尾。
       1 → 回调：提交线程已经从 submit() 返回 STATUS_PENDING 并把对象交给
              回调，此刻回调是唯一持有者，负责完成并回池。
       2 / 3：另一个持有者已经认领，回调直接退出。
       回调到达的前提是 miniport 保留了 token 并让 submit() 返回
       STATUS_PENDING（见 ControlSubmitSlotMessage），所以看到 0 时提交线程
       一定会从 submit() 返回并收尾。0 → 2 与 0 → 1 的 CAS 只有一个能成功，
       所以完成不会重复；状态 0 时提交线程必定还会返回并收尾，所以完成也不会
       丢失。回池最早发生在 submit() 返回之后，提交路径在 submit() 内对对象的
       任何读写都不会落到已回池对象上。 */
    ownerState = InterlockedCompareExchange(&asyncRequest->CompletionState, 2, 0);
    if (ownerState == 1) {
        (VOID)ControlSettleAsyncSlotRequest(asyncRequest, Status, TRUE);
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

    context = AsyncRequest->SessionContext;
    submit = (PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)context->ControlSubmitRoutine;
    token = ControlTransportRuntimeNextToken(context);
    if (submit == NULL || token == 0ull) {
        (VOID)ControlSettleAsyncSlotRequest(
            AsyncRequest,
            STATUS_DEVICE_NOT_READY,
            TRUE);
        return STATUS_SUCCESS;
    }

    /* CompletionState 由 AcquireSlotRequest 重置为 0；这里不再直接写，避免把
       abandon 路径刚认领的 3 覆盖回 0。 */
    AsyncRequest->CompletionStatus = STATUS_UNSUCCESSFUL;
    (VOID)InterlockedExchange64(&AsyncRequest->ActiveToken, (LONG64)token);

    status = submit(
        context->ControlMiniportContext,
        (UINT64)(ULONG_PTR)AsyncRequest,
        (PYUMEDISK_MESSAGE)AsyncRequest->MessageBuffer,
        AsyncRequest->MessageBufferSize,
        token);

    if (status == STATUS_PENDING) {
        /* 这次 CAS 只在 submit() 返回之后执行，它就是所有权转移点：
           0 → 1 把对象交给回调（回调看到 1 后完成并回池）；读到 2 说明回调
           先运行并把结果留在 CompletionStatus，由提交线程收尾；读到 3 说明
           force/abandon 已经完成。无论哪条分支，回池都不早于 submit() 返回。 */
        ownerState = InterlockedCompareExchange(&AsyncRequest->CompletionState, 1, 0);
        if (ownerState == 2) {
            (VOID)ControlSettleAsyncSlotRequest(
                AsyncRequest,
                AsyncRequest->CompletionStatus,
                TRUE);
            return STATUS_SUCCESS;
        }
        if (ownerState == 0) {
            return STATUS_PENDING;
        }
        /* 3：force/abandon 已经完成这个请求。 */
        return STATUS_SUCCESS;
    }

    /* miniport 没有保留 token，不会再有回调；回调也可能已经在 submit 内
       先运行并把状态留在 2。两条路径都交给同一个 CAS：状态 2 使用回调写入的
       结果，其余使用本次 submit 的返回值。 */
    ownerState = InterlockedCompareExchange(&AsyncRequest->CompletionState, 0, 0);
    (VOID)ControlSettleAsyncSlotRequest(
        AsyncRequest,
        ownerState == 2 ? AsyncRequest->CompletionStatus : status,
        TRUE);
    return STATUS_SUCCESS;
}

/* 关闭预算用完后，由 abandon 路径调用。目标不是尽快完成请求，而是让 miniport
   手里的输出缓冲继续有效：METHOD_OUT_DIRECT 的输出缓冲由 I/O manager 在 IRP
   完成时释放，所以一旦完成，miniport 后续的写就落在已释放的映射上。
   按 CompletionState 区分：
   - 1：submit() 已返回 STATUS_PENDING，token 在 miniport 手里。只清 token，
        WDFREQUEST 连同 IRP 一起保留，不完成、不回池。buffer 与系统映射随 IRP
        一直有效；miniport 的迟到回调因为 token 已清而变成空操作。
   - 0 / 2：提交路径仍拥有对象（submit() 还没返回，或回调把结果留给了提交
        路径）。这里不碰，由提交路径自己收尾；只有它知道 miniport 是否保留了
        token。
   - 3：另一个 owner 已经完成，不能再动。
   保留的请求不归还对象池，runtime 内存也不释放：miniport 可能仍持有 owner
   指针和 KernelVa。 */
VOID
ControlAbandonAsyncSlotRequest(
    _Inout_opt_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    LONG state;

    if (SlotRequest == NULL) {
        return;
    }

    state = InterlockedCompareExchange(&SlotRequest->CompletionState, 0, 0);
    if (state == 1) {
        (VOID)InterlockedExchange64(&SlotRequest->ActiveToken, 0);
    }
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
   the command that happened to create it: a read batch carries the largest
   request body of them all. */
static
ULONG
ControlSlotMessageBufferSizeMax(
    VOID
)
{
    ULONG payloadSize;

    payloadSize = (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();
    if ((ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS) > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS);
    }

    if ((ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS) > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS);
    }

    return (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadSize);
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
