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

/*
 * A claimed completion keeps only the fields it needs; the slot object itself
 * goes back to the free list immediately afterwards, so nothing below may
 * dereference it again.
 */
typedef struct _CONTROL_SLOT_CLAIM {
    PCONTROL_SESSION Session;
    PCONTROL_DISK Disk;
    ULONG64 DiskGeneration;
    WDFREQUEST Request;
    ULONG_PTR Information;
    CONTROL_SLOT_KIND Kind;
} CONTROL_SLOT_CLAIM;

/*
 * The single ownership transition. Caller holds Runtime->Lock. Token is NULL
 * for revocation (which owns by session), RequireSubmitted is set there so a
 * slot still inside the submit path is never touched. The slot leaves the
 * active table exactly once; every loser of this race returns FALSE.
 */
static
BOOLEAN
ControlSlotClaimLocked(
    _In_ PCONTROL_SLOT Slot,
    _In_opt_ const ULONG64 *Token,
    _In_opt_ PCONTROL_SESSION Session,
    _In_ BOOLEAN RequireSubmitted,
    _Out_ CONTROL_SLOT_CLAIM *Claim)
{
    if (Slot->Settled || (Slot->Session == NULL)) {
        return FALSE;
    }
    if (RequireSubmitted && !Slot->Submitted) {
        return FALSE;
    }
    if ((Session != NULL) && (Slot->Session != Session)) {
        return FALSE;
    }
    if ((Token != NULL) && (Slot->Token != *Token)) {
        return FALSE;
    }

    Slot->Settled = TRUE;
    RemoveEntryList(&Slot->Link);

    Claim->Session = Slot->Session;
    Claim->Disk = Slot->Disk;
    Claim->DiskGeneration = Slot->DiskGeneration;
    Claim->Request = Slot->Request;
    Claim->Information = Slot->Information;
    Claim->Kind = Slot->Kind;
    return TRUE;
}

/*
 * Outside Runtime->Lock: one request/watch/event completion and the release
 * of the slot and its PendingSlots reference. Both paths (miniport callback
 * and close revocation) end here, so a slot can only be completed once.
 */
static
VOID
ControlSlotFinish(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ PCONTROL_SLOT Slot,
    _In_ const CONTROL_SLOT_CLAIM *Claim,
    _In_ NTSTATUS Status)
{
    switch (Claim->Kind) {
    case ControlSlotWatch:
        if (Claim->Disk != NULL) {
            ControlSessionWatchComplete(Claim->Session,
                                        Claim->Disk,
                                        Claim->DiskGeneration,
                                        Status);
        }
        break;

    case ControlSlotEvent:
        if (Claim->Disk != NULL) {
            ControlSessionEventComplete(Claim->Session,
                                        Claim->Disk,
                                        Claim->DiskGeneration,
                                        Status);
        }
        break;

    case ControlSlotReadBatch:
    case ControlSlotWriteBatch:
    case ControlSlotCancel:
    default:
        if (Claim->Request != NULL) {
            if (NT_SUCCESS(Status)) {
                WdfRequestCompleteWithInformation(Claim->Request,
                                                  Status,
                                                  Claim->Information);
            } else {
                WdfRequestComplete(Claim->Request, Status);
            }
        }
        break;
    }

    ControlSlotReturn(Runtime, Slot);
    ControlRuntimeReleaseSlot(Runtime);
}

static
VOID
ControlSlotSettleInline(
    _In_ PCONTROL_SLOT Slot,
    _In_ ULONG64 Token,
    _In_ LONG Result)
{
    /*
     * The miniport settled the command inside the call and will not call
     * back for this token. ControlSlotComplete may lose to a close
     * revocation that claimed the slot first; then it completes nothing.
     */
    ControlSlotComplete((UINT64)(ULONG_PTR)Slot, Token, Result);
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
    ULONG64 token;
    LONG result;
    KIRQL oldIrql;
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
    token = slot->Token;

    /*
     * Publish the fully filled slot before the miniport can call back. The
     * revocation side only considers slots with Submitted set, and a slot
     * cannot be revoked while SubmitRefs keeps this call on the stack.
     */
    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    slot->Submitted = TRUE;
    KeReleaseSpinLock(&runtime->Lock, oldIrql);

    result = ((PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)submitRoutine)(
        miniportContext,
        (UINT64)(ULONG_PTR)slot,
        /*
         * The buffer starts with the 28-byte SRB_IO_CONTROL prefix; the
         * submit routine takes the YUMEDISK_MESSAGE that follows it.
         */
        ControlMessageAt(MessageBuffer),
        MessageSize,
        token);

    /*
     * An inline result is settled before SubmitRefs is released. The removal
     * path waits for SubmitRefs before it stops the unit and close revokes
     * slots afterwards; keeping the settle inside that window means a slot
     * can never go back to the free list while its submit stack still runs.
     */
    if (result != STATUS_PENDING) {
        ControlSlotSettleInline(slot, token, result);
    }

    ControlSlotEndpointRelease(Disk);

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
ControlSlotSubmitControl(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _Out_ BOOLEAN *Submitted)
{
    ULONG64 submitRoutine = 0;
    ULONG64 miniportContext = 0;
    ULONG64 token;
    LONG result;
    KIRQL oldIrql;
    BOOLEAN attached;

    *Submitted = FALSE;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    attached = Disk->EndpointAttached &&
               (Disk->SubmitRoutine != 0) &&
               (Disk->MiniportContext != 0) &&
               ((Disk->Phase == ControlDiskConfiguring) ||
                (Disk->Phase == ControlDiskReady) ||
                (Disk->Phase == ControlDiskStopping) ||
                (Disk->Phase == ControlDiskEjectPending) ||
                (Disk->Phase == ControlDiskRemoving));
    *Submitted = attached;
    submitRoutine = Disk->SubmitRoutine;
    miniportContext = Disk->MiniportContext;
    if (attached) {
        InterlockedIncrement(&Disk->SubmitRefs);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!attached) {
        return STATUS_DEVICE_NOT_READY;
    }

    token = (ULONG64)InterlockedIncrement64(&Session->Runtime.NextToken);
    if (token == 0) {
        token = (ULONG64)InterlockedIncrement64(&Session->Runtime.NextToken);
    }

    /*
     * The call is synchronous and belongs to the disk teardown transaction
     * (ControlOps or the single close owner), so it takes no runtime request
     * count. SubmitRefs only keeps the endpoint alive for the call.
     */
    result = ((PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)submitRoutine)(
        miniportContext,
        0,
        ControlMessageAt(MessageBuffer),
        MessageSize,
        token);

    ControlSlotEndpointRelease(Disk);

    if (result == STATUS_PENDING) {
        /*
         * RemoveUnit must settle inside the call. A pending result would mean
         * the endpoint owns a token KMDF never registered for completion.
         */
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    return (NTSTATUS)result;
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
    CONTROL_SLOT_CLAIM claim;
    BOOLEAN claimed;
    KIRQL oldIrql;

    slot = (PCONTROL_SLOT)(ULONG_PTR)CompletionContext;
    if (slot == NULL) {
        return;
    }

    runtime = slot->Runtime;
    if (runtime == NULL) {
        return;
    }

    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    claimed = ControlSlotClaimLocked(slot,
                                     &Token,
                                     NULL,
                                     FALSE,
                                     &claim);
    KeReleaseSpinLock(&runtime->Lock, oldIrql);

    if (!claimed) {
        /*
         * Already settled by an inline result, an application cancel or the
         * close revocation. A late SCSI completion must not complete the
         * request twice or decrement PendingSlots again.
         */
        return;
    }

    ControlSlotFinish(runtime, slot, &claim, (NTSTATUS)Status);
}

VOID
ControlRuntimeRevokeSlots(
    _In_ PCONTROL_SESSION Session)
{
    PCONTROL_RUNTIME runtime;
    CONTROL_SLOT_CLAIM claim = {0};
    KIRQL oldIrql;

    runtime = &Session->Runtime;

    /*
     * The caller has already stopped admission, stopped every unit and
     * detached every endpoint, and each disk teardown waited for SubmitRefs.
     * Every remaining active slot is therefore owned by the miniport or was
     * settled inline; none is still being filled by a submitter. One claim
     * at a time keeps Runtime->Lock off the completion path.
     */
    for (;;) {
        PCONTROL_SLOT slot = NULL;
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&runtime->Lock, &oldIrql);
        for (entry = runtime->ActiveSlots.Flink;
             entry != &runtime->ActiveSlots;
             entry = entry->Flink) {
            PCONTROL_SLOT candidate =
                CONTAINING_RECORD(entry, CONTROL_SLOT, Link);

            if (ControlSlotClaimLocked(candidate,
                                       NULL,
                                       Session,
                                       TRUE,
                                       &claim)) {
                slot = candidate;
                break;
            }
        }
        KeReleaseSpinLock(&runtime->Lock, oldIrql);

        if (slot == NULL) {
            return;
        }

        ControlSlotFinish(runtime, slot, &claim, STATUS_CANCELLED);
    }
}

VOID
ControlRuntimeRevokeDiskSlots(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_RUNTIME runtime = &Session->Runtime;
    CONTROL_SLOT_CLAIM claim = {0};
    KIRQL oldIrql;

    /*
     * Called after this disk's endpoint was detached and closed, so the
     * miniport no longer writes the slot buffers. Completing the application
     * requests here lets the child device be removed even when the
     * application died without cancelling its posted batches.
     */
    for (;;) {
        PCONTROL_SLOT slot = NULL;
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&runtime->Lock, &oldIrql);
        for (entry = runtime->ActiveSlots.Flink;
             entry != &runtime->ActiveSlots;
             entry = entry->Flink) {
            PCONTROL_SLOT candidate =
                CONTAINING_RECORD(entry, CONTROL_SLOT, Link);

            if ((candidate->Disk == Disk) &&
                (candidate->DiskGeneration == Generation) &&
                ControlSlotClaimLocked(candidate,
                                       NULL,
                                       Session,
                                       TRUE,
                                       &claim)) {
                slot = candidate;
                break;
            }
        }
        KeReleaseSpinLock(&runtime->Lock, oldIrql);

        if (slot == NULL) {
            return;
        }

        ControlSlotFinish(runtime, slot, &claim, STATUS_CANCELLED);
    }
}
