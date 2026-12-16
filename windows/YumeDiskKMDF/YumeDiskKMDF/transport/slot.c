/*++
    transport/slot.c - direct endpoint submission and completion.

    Every submission names its own slot object through CompletionContext; the
    miniport hands that value back untouched and the slot names the disk, the
    session and (when present) the application request. A completion never
    dereferences the disk beyond its generation check, so a reused disk id
    cannot absorb a late completion from a previous child.
--*/

#include "../bus/disk.h"
#include "../control/message.h"
#include "../session/event.h"
#include "../session/session.h"
#include "runtime.h"
#include "slot.h"

static ULONG64
ControlSlotNextToken(_In_ PCONTROL_RUNTIME Runtime)
{
    ULONG64 token;
    do {
        token = (ULONG64)InterlockedIncrement64(&Runtime->NextToken);
    } while (token == 0);
    return token;
}

/* Admission for short application commands is held by the runtime. Configure
   and teardown belong to an existing transaction, even during close. */
static NTSTATUS
ControlSlotAdmissionLocked(_In_ PCONTROL_DISK Disk, _In_ ULONG Command)
{
    BOOLEAN allowed;
    switch (Command) {
    case YumeDiskCommandConfigureUnit:
        allowed = Disk->Phase == ControlDiskConfiguring;
        break;
    case YumeDiskCommandRemoveUnit:
    case YumeDiskCommandDetachControl:
        allowed = Disk->Phase == ControlDiskRemoving;
        break;
    case YumeDiskCommandNotifyDataChanged:
    case YumeDiskCommandStopResponse:
        allowed = ControlDiskIsPublishedLocked(Disk);
        break;
    case YumeDiskCommandCancelSlot:
    case YumeDiskCommandReadBatch:
    case YumeDiskCommandWriteBatch:
    case YumeDiskCommandSubmitEventSlot:
    case YumeDiskCommandWatchUnitStop:
        if (Disk->Session->State != ControlSessionActive) {
            return ControlSessionStateStatus(Disk->Session->State);
        }
        allowed = (Disk->Phase == ControlDiskConfiguring) || ControlDiskIsPublishedLocked(Disk);
        break;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    return allowed ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static NTSTATUS
ControlSlotEndpoint(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                    _In_ ULONG Command, _Out_ CONTROL_ENDPOINT *Endpoint)
{
    PCONTROL_SESSION session = Disk->Session;
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    status = ControlSlotAdmissionLocked(Disk, Command);
    if (NT_SUCCESS(status)) {
        if ((Disk->Generation != Generation) || !ControlDiskHasEndpointLocked(Disk)) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            *Endpoint = Disk->Endpoint;
            ControlDrainAcquireLocked(&Disk->SubmitRefs);
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
    return status;
}

/* Short commands never pend. Use the exact wire length, excluding any union
   padding. CancelSlot can complete a batch recursively inside Submit. */
typedef struct _CONTROL_SHORT_MESSAGE {
    YUMEDISK_HEADER Header;
    union {
        YUMEDISK_CONFIGURE_UNIT Configure;
        YUMEDISK_REMOVE_UNIT Remove;
        YUMEDISK_CONTROL_ENDPOINT Detach;
        YUMEDISK_CANCEL_SLOT Cancel;
        YUMEDISK_STOP_RESPONSE Stop;
    } Payload;
} CONTROL_SHORT_MESSAGE;
C_ASSERT(FIELD_OFFSET(CONTROL_SHORT_MESSAGE, Payload) == YUMEDISK_MESSAGE_BASE_SIZE);

static NTSTATUS
ControlSlotSendSync(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                    _In_ ULONG Command, _In_opt_ const VOID *Payload, _In_ ULONG Length,
                    _In_ ULONG64 TxId, _In_ ULONG Flags)
{
    CONTROL_SHORT_MESSAGE message;
    CONTROL_ENDPOINT endpoint;
    NTSTATUS status;
    ULONG size;

    if ((Length > sizeof(message.Payload)) || ((Length != 0) && (Payload == NULL))) {
        return STATUS_INVALID_PARAMETER;
    }
    status = ControlSlotEndpoint(Disk, Generation, Command, &endpoint);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE + Length;
    ControlMessageInit(ControlMessageAt(&message), size, Command,
                       ControlSessionGetId(Disk->Session), 0, Length);
    message.Header.TxId = TxId;
    message.Header.Flags = Flags;
    if (Length != 0) {
        RtlCopyMemory(&message.Payload, Payload, Length);
    }
    status = endpoint.Submit(endpoint.Context, 0, ControlMessageAt(&message), size,
                             ControlSlotNextToken(&Disk->Session->Runtime), 0);
    ControlDrainRelease(&Disk->SubmitRefs);
    return status == STATUS_PENDING ? STATUS_DEVICE_PROTOCOL_ERROR : status;
}

NTSTATUS
ControlSlotSubmitControl(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                         _In_ ULONG Command, _In_ const VOID *Payload, _In_ ULONG Length)
{
    return ControlSlotSendSync(Disk, Generation, Command, Payload, Length, 0, 0);
}

NTSTATUS
ControlSlotForwardControl(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                          _In_ const YUMEDISK_MESSAGE *Input)
{
    return ControlSlotSendSync(Disk, Generation, Input->Header.Command, Input->Payload,
                               Input->Header.PayloadLength, Input->Header.TxId, Input->Header.Flags);
}

NTSTATUS
ControlSlotCancelBatch(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                       _In_ const YUMEDISK_CANCEL_SLOT *Cancel)
{
    return ControlSlotSubmitControl(Disk, Generation, YumeDiskCommandCancelSlot, Cancel, sizeof(*Cancel));
}

/* Runtime->Lock. Always retire the token. If cancellation owns the request,
   leave the final status for it instead of freeing the mapped output now. */
static BOOLEAN
ControlSlotClaimLocked(_Inout_ PCONTROL_SLOT Slot, _In_ NTSTATUS Status)
{
    NT_ASSERT(Slot->Token != 0);
    Slot->Token = 0;
    Slot->FinalStatus = Status;
    if (Slot->CancelState == ControlCancelArmed) {
        return NT_SUCCESS(WdfRequestUnmarkCancelable(Slot->Request));
    }
    return Slot->CancelState == ControlCancelNone;
}

static VOID
ControlSlotFinish(_In_ PCONTROL_SLOT Slot)
{
    PCONTROL_DISK disk = Slot->Disk;
    NTSTATUS status = Slot->FinalStatus;

    switch (Slot->Kind) {
    case ControlSlotWatch:
        ControlDiskWatchComplete(disk, Slot->DiskGeneration, status);
        break;
    case ControlSlotEvent:
        ControlSessionEventComplete(disk->Session, disk, Slot->DiskGeneration, status);
        break;
    case ControlSlotBatch:
        WdfRequestCompleteWithInformation(Slot->Request, status,
                                          NT_SUCCESS(status) ? Slot->Information : 0);
        break;
    }
    ControlSlotReturn(Slot);
}

/* ControlCancelRunning pins the slot across the unlocked call. The last of
   cancellation and miniport completion finishes the request. Writes can still
   return settled ACKs and Closed records, even when cancellation won. */
static VOID
ControlSlotWithdraw(_In_ PCONTROL_BATCH_CONTEXT Batch)
{
    PCONTROL_SLOT slot = Batch->Slot;
    PCONTROL_RUNTIME runtime = slot->Runtime;
    KIRQL oldIrql;
    BOOLEAN finish;

    (VOID)ControlSlotCancelBatch(slot->Disk, slot->DiskGeneration, &Batch->Cancel);
    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    slot->CancelState = ControlCancelNone;
    finish = slot->Token == 0;
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
    if (finish) {
        ControlSlotFinish(slot);
    }
}

static EVT_WDF_REQUEST_CANCEL ControlSlotEvtCancel;

static VOID
ControlSlotEvtCancel(_In_ WDFREQUEST Request)
{
    PCONTROL_BATCH_CONTEXT batch = ControlGetBatchContext(Request);
    PCONTROL_SLOT slot = batch->Slot;
    PCONTROL_RUNTIME runtime = slot->Runtime;
    KIRQL oldIrql;

    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    NT_ASSERT(slot->CancelState == ControlCancelArmed);
    if (slot->Token == 0) {
        /* Completion lost the unmark race and left its result for us. */
        KeReleaseSpinLock(&runtime->Lock, oldIrql);
        ControlSlotFinish(slot);
        return;
    }
    slot->CancelState = ControlCancelRunning;
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
    ControlSlotWithdraw(batch);
}

/* Only arm a batch the miniport has actually queued. An earlier cancellation
   is reported by MarkCancelableEx; an earlier completion invalidated Token. */
static VOID
ControlSlotArmCancel(_In_ PCONTROL_SLOT Slot, _In_ ULONG64 Token)
{
    PCONTROL_RUNTIME runtime = Slot->Runtime;
    PCONTROL_BATCH_CONTEXT batch;
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    if (Slot->Token != Token) {
        KeReleaseSpinLock(&runtime->Lock, oldIrql);
        return;
    }
    batch = ControlGetBatchContext(Slot->Request);
    batch->Slot = Slot;
    status = WdfRequestMarkCancelableEx(Slot->Request, ControlSlotEvtCancel);
    Slot->CancelState = NT_SUCCESS(status) ? ControlCancelArmed : ControlCancelRunning;
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
    if (!NT_SUCCESS(status)) {
        ControlSlotWithdraw(batch);
    }
}

static VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status)
{
    PCONTROL_SLOT slot = (PCONTROL_SLOT)(ULONG_PTR)CompletionContext;
    PCONTROL_RUNTIME runtime;
    BOOLEAN finish;
    KIRQL oldIrql;

    if ((slot == NULL) || (Token == 0)) {
        return;
    }
    runtime = slot->Runtime;
    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    finish = (slot->Token == Token) && ControlSlotClaimLocked(slot, (NTSTATUS)Status);
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
    if (finish) {
        ControlSlotFinish(slot);
    }
}

NTSTATUS
ControlSlotSubmit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_opt_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information)
{
    PCONTROL_RUNTIME runtime = &Disk->Session->Runtime;
    PCONTROL_SLOT slot;
    CONTROL_ENDPOINT endpoint;
    ULONG64 token;
    LONG result;
    NTSTATUS status;

    NT_ASSERT((Kind == ControlSlotBatch) == (Request != NULL));
    status = ControlSlotEndpoint(Disk, Generation, ControlMessageAt(MessageBuffer)->Header.Command, &endpoint);
    if (!NT_SUCCESS(status)) {
        goto reject;
    }
    slot = ControlSlotAcquire(runtime);
    if (slot == NULL) {
        ControlDrainRelease(&Disk->SubmitRefs);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto reject;
    }

    slot->Disk = Disk;
    slot->DiskGeneration = Generation;
    slot->Request = Request;
    slot->Information = Information;
    slot->Kind = Kind;
    slot->CancelState = ControlCancelNone;
    token = ControlSlotNextToken(runtime);
    ControlSlotPublish(slot, token);

    result = endpoint.Submit(
        endpoint.Context,
        (UINT64)(ULONG_PTR)slot,
        ControlMessageAt(MessageBuffer),
        MessageSize,
        token,
        (UINT64)(ULONG_PTR)&ControlSlotComplete);

    /* A pending call may already have completed and returned the slot. */
    if (result != STATUS_PENDING) {
        ControlSlotComplete((UINT64)(ULONG_PTR)slot, token, result);
    } else if (Kind == ControlSlotBatch) {
        ControlSlotArmCancel(slot, token);
    }
    ControlDrainRelease(&Disk->SubmitRefs);
    return (NTSTATUS)result;

reject:
    if (Request != NULL) {
        WdfRequestComplete(Request, status);
    }
    return status;
}

NTSTATUS
ControlSlotSubmitWatch(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    KIRQL oldIrql;
    NTSTATUS status;

    buffer = ControlMessageAllocate((ULONG)YUMEDISK_MESSAGE_BASE_SIZE);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       (ULONG)YUMEDISK_MESSAGE_BASE_SIZE,
                       YumeDiskCommandWatchUnitStop,
                       ControlSessionGetId(Session),
                       0,
                       0);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        Disk->WatchPending ||
        (Disk->Phase != ControlDiskConfiguring)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        ControlMessageFree(buffer);
        return STATUS_DEVICE_BUSY;
    }
    Disk->WatchPending = TRUE;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    status = ControlSlotSubmit(Disk, Generation, NULL, buffer,
                               (ULONG)YUMEDISK_MESSAGE_BASE_SIZE, ControlSlotWatch, 0);

    if (!NT_SUCCESS(status)) {
        /* Only undo a rejected submission. Inline completion already owns
           its final status. Never disarm a newer generation. */
        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        if (Disk->Generation == Generation) {
            Disk->WatchPending = FALSE;
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);
    }

    ControlMessageFree(buffer);
    return status;
}
