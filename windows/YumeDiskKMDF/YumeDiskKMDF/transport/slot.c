/*++
    transport/slot.c - direct endpoint submission and completion.

    Every submission names its own slot object through CompletionContext; the
    miniport hands that value back untouched and the slot names the disk, the
    session and (when present) the application request. A completion never
    dereferences the disk beyond its generation check, so a reused disk id
    cannot absorb a late completion from a previous child.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "../transport/runtime.h"
#include "slot.h"

static
VOID
ControlSlotEndpointRelease(
    _In_ PCONTROL_DISK Disk)
{
    if (InterlockedDecrement(&Disk->SubmitRefs) == 0) {
        KeSetEvent(&Disk->SubmitDoneEvent, IO_NO_INCREMENT, FALSE);
    }
}

static
NTSTATUS
ControlSlotEndpoint(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _Out_ ULONG64 *SubmitRoutine,
    _Out_ ULONG64 *MiniportContext,
    _Out_ ULONG64 *Generation)
{
    KIRQL oldIrql;
    BOOLEAN attached;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    attached = Disk->EndpointAttached &&
               (Disk->SubmitRoutine != 0) &&
               ((Disk->Phase == ControlDiskConfiguring) ||
                (Disk->Phase == ControlDiskReady) ||
                (Disk->Phase == ControlDiskStopping) ||
                (Disk->Phase == ControlDiskEjectPending));
    *SubmitRoutine = Disk->SubmitRoutine;
    *MiniportContext = Disk->MiniportContext;
    *Generation = Disk->Generation;
    if (attached) {
        InterlockedIncrement(&Disk->SubmitRefs);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return attached ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

static
VOID
ControlSlotSettleInline(
    _In_ PCONTROL_SLOT Slot,
    _In_ LONG Result)
{
    /*
     * The miniport settled the command inside the call and will not call
     * back for this token; run the completion path once for this slot.
     */
    ControlSlotComplete((UINT64)(ULONG_PTR)Slot, Slot->Token, Result);
}

static
NTSTATUS
ControlSlotSubmitInternal(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information)
{
    PCONTROL_RUNTIME runtime;
    PCONTROL_SLOT slot;
    ULONG64 submitRoutine = 0;
    ULONG64 miniportContext = 0;
    ULONG64 generation = 0;
    LONG result;
    NTSTATUS status;

    runtime = &Session->Runtime;

    status = ControlRuntimeAdmitSlot(Session);
    if (!NT_SUCCESS(status)) {
        if (Request != NULL) {
            WdfRequestComplete(Request, status);
        }
        return status;
    }

    status = ControlSlotEndpoint(Session,
                                 Disk,
                                 &submitRoutine,
                                 &miniportContext,
                                 &generation);
    if (!NT_SUCCESS(status)) {
        ControlRuntimeReleaseSlot(runtime);
        if (Request != NULL) {
            WdfRequestComplete(Request, status);
        }
        return status;
    }

    slot = ControlSlotAcquire(runtime, 0);
    if (slot == NULL) {
        ControlSlotEndpointRelease(Disk);
        ControlRuntimeReleaseSlot(runtime);
        if (Request != NULL) {
            WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    slot->Session = Session;
    slot->Disk = Disk;
    slot->DiskGeneration = generation;
    slot->Request = Request;
    slot->Information = Information;
    slot->Kind = Kind;

    result = ((PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)submitRoutine)(
        miniportContext,
        (UINT64)(ULONG_PTR)slot,
        /*
         * The buffer starts with the 28-byte SRB_IO_CONTROL prefix; the
         * submit routine takes the YUMEDISK_MESSAGE that follows it.
         */
        ControlMessageAt(MessageBuffer),
        MessageSize,
        slot->Token);

    /*
     * The removal path waits for SubmitRefs to reach zero before it calls
     * RemoveUnit; a completion may already have run inline, which is fine
     * because it does not touch SubmitRefs.
     */
    ControlSlotEndpointRelease(Disk);

    if (result != STATUS_PENDING) {
        ControlSlotSettleInline(slot, result);
    }

    return (NTSTATUS)result;
}

NTSTATUS
ControlSlotSubmit(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information)
{
    return ControlSlotSubmitInternal(Session,
                                     Disk,
                                     Request,
                                     MessageBuffer,
                                     MessageSize,
                                     Kind,
                                     Information);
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
    Disk->WatchStatus = STATUS_PENDING;
    KeClearEvent(&Disk->WatchEvent);
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    status = ControlSlotSubmitInternal(Session,
                                       Disk,
                                       NULL,
                                       buffer,
                                       (ULONG)YUMEDISK_MESSAGE_BASE_SIZE,
                                       ControlSlotWatch,
                                       0);

    if (!NT_SUCCESS(status)) {
        BOOLEAN stale;

        /*
         * The submission never reached the miniport (admission or endpoint
         * refused it), so no completion will clear the flag. An inline
         * completion has already set a final WatchStatus and is not
         * touched here.
         */
        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        stale = Disk->WatchPending &&
                (Disk->WatchStatus == STATUS_PENDING);
        if (stale) {
            Disk->WatchPending = FALSE;
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (stale) {
            KeSetEvent(&Disk->WatchEvent, IO_NO_INCREMENT, FALSE);
        }
    }

    /*
     * An inline failure is delivered through the completion path, which has
     * already cleared WatchPending and signalled WatchEvent. The caller sees
     * the status and decides whether the disk can still be used.
     */
    ControlMessageFree(buffer);
    return status;
}

VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status)
{
    PCONTROL_SLOT slot;
    PCONTROL_RUNTIME runtime;
    NTSTATUS status;

    slot = (PCONTROL_SLOT)(ULONG_PTR)CompletionContext;
    if ((slot == NULL) || (slot->Token != Token) || (slot->Session == NULL)) {
        return;
    }

    runtime = slot->Runtime;
    status = (NTSTATUS)Status;

    switch (slot->Kind) {
    case ControlSlotWatch:
        if (slot->Disk != NULL) {
            ControlSessionWatchComplete(slot->Session,
                                        slot->Disk,
                                        slot->DiskGeneration,
                                        status);
        }
        break;

    case ControlSlotEvent:
        if (slot->Disk != NULL) {
            ControlSessionEventComplete(slot->Session,
                                        slot->Disk,
                                        slot->DiskGeneration,
                                        status);
        }
        break;

    case ControlSlotReadBatch:
    case ControlSlotWriteBatch:
    case ControlSlotCancel:
    default:
        if (slot->Request != NULL) {
            if (NT_SUCCESS(status)) {
                WdfRequestCompleteWithInformation(slot->Request,
                                                  status,
                                                  slot->Information);
            } else {
                WdfRequestComplete(slot->Request, status);
            }
        }
        break;
    }

    ControlSlotReturn(runtime, slot);
    ControlRuntimeReleaseSlot(runtime);
}
