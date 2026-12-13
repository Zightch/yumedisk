/*++
    bus/disk.c - per-disk node: transaction order, routing entry points and
    the two removal paths.

    The node owns the child device, the adapter endpoint, the unit watch and
    the DeviceRemoved record it may generate. The session owns the table and
    the id; nothing here calls a sibling node. Every miniport call and every
    PnP wait runs outside the session lock.
--*/

#include "../control/message.h"
#include "../control/media/section.h"
#include "../core/defs.h"
#include "../core/memory.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "bus.h"
#include "disk.h"

#include <ntddscsi.h>

static
VOID
ControlDiskCompleteShort(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_opt_ PYUMEDISK_MESSAGE Input,
    _In_ NTSTATUS Status)
{
    PVOID output = NULL;
    size_t outputLength = 0;

    /* 成功和失败都走线协议头：IOCTL 本身失败会把 NTSTATUS 压成 Win32 错误，
       上层只能拿到 UNSUCCESSFUL，看不到具体原因（例如 SCSI 版本不匹配）。
       只有连输出缓冲区都拿不到时才让 IOCTL 失败。 */
    if ((Input != NULL) &&
        NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
            Request,
            (size_t)YUMEDISK_MESSAGE_BASE_SIZE,
            &output,
            &outputLength)) &&
        (outputLength >= (size_t)YUMEDISK_MESSAGE_BASE_SIZE)) {
        PYUMEDISK_MESSAGE response = (PYUMEDISK_MESSAGE)output;

        RtlZeroMemory(response, YUMEDISK_MESSAGE_BASE_SIZE);
        response->Header.Size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
        response->Header.Command = Input->Header.Command;
        response->Header.Status = Status;
        response->Header.SessionId = ControlSessionGetId(Session);
        response->Header.TxId = Input->Header.TxId;
        response->Header.DiskHandle = Input->Header.DiskHandle;
        response->Header.Flags = Input->Header.Flags;
        response->Header.PayloadLength = 0;

        WdfRequestCompleteWithInformation(Request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)YUMEDISK_MESSAGE_BASE_SIZE);
        return;
    }

    if (NT_SUCCESS(Status)) {
        WdfRequestCompleteWithInformation(Request, Status, 0);
    } else {
        WdfRequestComplete(Request, Status);
    }
}

NTSTATUS
ControlDiskAllocate(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _In_ ULONG64 Generation,
    _Out_ PCONTROL_DISK *Disk)
{
    KIRQL oldIrql;
    ULONG index;
    PCONTROL_DISK disk = NULL;

    *Disk = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        /*
         * Close may have flipped the state after BeginOp. Both this check and
         * the close wake-up scan run under the same lock, so a row is either
         * visible to that scan or refused here; it cannot start waiting for a
         * child that close will never wake.
         */
        CONTROL_SESSION_STATE state = Session->State;

        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return ControlSessionStateStatus(state);
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if ((Session->Disks[index].Phase != ControlDiskFree) &&
            (Session->Disks[index].Id == DiskId)) {
            /* The id is claimed atomically under this lock, so two creates
               of the same id cannot both win. */
            KeReleaseSpinLock(&Session->Lock, oldIrql);
            return STATUS_OBJECT_NAME_COLLISION;
        }
    }

    /*
     * An unconsumed lifecycle record for this id means the application has
     * not seen the previous generation go away; reusing the handle now would
     * race that delivery. A retryable code is part of the contract.
     */
    if (ControlSessionPendingEventLocked(Session, DiskId)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return STATUS_DELETE_PENDING;
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (Session->Disks[index].Phase == ControlDiskFree) {
            disk = &Session->Disks[index];
            break;
        }
    }
    if (disk == NULL) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->Session = Session;
    disk->Id = DiskId;
    disk->Generation = (Generation != 0) ? Generation
                                         : (ULONG64)InterlockedIncrement64(
                                               (volatile LONG64 *)
                                               &Session->NextGeneration);
    disk->Phase = ControlDiskStarting;
    disk->StopKind = ControlStopNone;
    disk->EjectAttempt = 0;
    RtlZeroMemory(disk->FriendlyName, sizeof(disk->FriendlyName));
    disk->NamePending = FALSE;

    disk->ChildDevice = NULL;
    disk->ChildPdo = NULL;
    disk->ChildReported = FALSE;
    disk->ChildMissing = FALSE;
    disk->ChildGone = FALSE;

    disk->StartSettled = FALSE;
    disk->StartStatus = STATUS_PENDING;

    disk->MiniportDeviceObject = NULL;
    disk->SubmitRoutine = 0;
    disk->MiniportContext = 0;
    disk->EndpointAttached = FALSE;

    disk->WatchPending = FALSE;
    disk->WatchStatus = STATUS_PENDING;

    disk->SubmitRefs = 0;
    KeClearEvent(&disk->SubmitDoneEvent);
    disk->SyncRefs = 0;
    KeClearEvent(&disk->SyncDoneEvent);

    disk->EventArmed = FALSE;
    disk->EventSlotId = 0;

    disk->PrepareRequest = NULL;
    disk->PrepareDecided = FALSE;
    disk->PrepareDecision = STATUS_PENDING;

    KeClearEvent(&disk->ChildGoneEvent);
    KeClearEvent(&disk->StartEvent);
    KeClearEvent(&disk->WatchEvent);
    KeClearEvent(&disk->PrepareArriveEvent);

    KeReleaseSpinLock(&Session->Lock, oldIrql);

    *Disk = disk;
    return STATUS_SUCCESS;
}

VOID
ControlDiskWaitSubmits(
    _In_ PCONTROL_DISK Disk)
{
    for (;;) {
        if (InterlockedCompareExchange(&Disk->SubmitRefs, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Disk->SubmitDoneEvent);
        if (InterlockedCompareExchange(&Disk->SubmitRefs, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Disk->SubmitDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

VOID
ControlDiskWaitSync(
    _In_ PCONTROL_DISK Disk)
{
    for (;;) {
        if (InterlockedCompareExchange(&Disk->SyncRefs, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Disk->SyncDoneEvent);
        if (InterlockedCompareExchange(&Disk->SyncRefs, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Disk->SyncDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

VOID
ControlDiskRelease(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    WDFREQUEST prepare = NULL;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) || (Generation == 0)) {
        /* A rollback or finalizer from an earlier instance must not clear a
           row that a new create already owns. */
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return;
    }

    /* Every teardown path cancels the handshake before releasing; take a
       leftover request out here so the row never hides a pended IOCTL. */
    prepare = Disk->PrepareRequest;
    Disk->PrepareRequest = NULL;

    Disk->Phase = ControlDiskFree;
    /*
     * Invalidate the identity: a completion that captured the previous
     * generation must be discarded even before the row is reused.
     */
    Disk->Generation = 0;
    Disk->StopKind = ControlStopNone;
    Disk->ChildDevice = NULL;
    Disk->ChildPdo = NULL;
    Disk->ChildReported = FALSE;
    Disk->ChildMissing = FALSE;
    Disk->ChildGone = FALSE;
    Disk->StartSettled = FALSE;
    Disk->MiniportDeviceObject = NULL;
    Disk->SubmitRoutine = 0;
    Disk->MiniportContext = 0;
    Disk->EndpointAttached = FALSE;
    Disk->WatchPending = FALSE;
    Disk->EventArmed = FALSE;
    Disk->PrepareDecided = FALSE;
    Disk->PrepareDecision = STATUS_PENDING;
    RtlZeroMemory(Disk->FriendlyName, sizeof(Disk->FriendlyName));
    Disk->NamePending = FALSE;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (prepare != NULL) {
        WdfRequestComplete(prepare, STATUS_CANCELLED);
    }

    /* The released row may have left a cached lifecycle record (published
       create failure); a waiting application slot must see it now. */
    ControlSessionDeliverReleasedPending(session);

    /* No create may keep waiting on a row that no longer exists. */
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

VOID
ControlDiskEmitDeviceRemoved(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    YUMEDISK_DISK_EVENT record;
    ULONG diskId = 0;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    /*
     * The caller may have lost the row while it waited: a released or reused
     * row must not emit an event for its successor. The check and the id
     * snapshot share the lock; the id is captured so the record cannot follow
     * a reused row either.
     */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        (Disk->Phase == ControlDiskFree)) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return;
    }
    diskId = Disk->Id;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    RtlZeroMemory(&record, sizeof(record));
    record.EventKind = (UINT32)YumeDiskDiskEventDeviceRemoved;
    record.Flags = 0;
    record.Status = STATUS_SUCCESS;
    record.DiskHandle = diskId;

    ControlSessionDeliverEvent(session, &record);
}

/* ------------------------------------------------------------------ */
/* PrepareReady handshake                                              */
/* ------------------------------------------------------------------ */

static
VOID
ControlDiskCompletePrepare(
    _In_opt_ WDFREQUEST Request,
    _In_ NTSTATUS Status)
{
    if (Request != NULL) {
        WdfRequestComplete(Request, Status);
    }
}

/*
 * Record the create's decision without completing the pending request. The
 * commit point records first, publishes the row, and only then releases SCSI
 * (see ControlDiskPrepareComplete). The first decision wins; a later
 * conflicting decision (close cancelling the handshake) leaves the stored one.
 * Returns STATUS_SUCCESS only when the stored decision equals the requested
 * one and the row still belongs to this generation.
 */
NTSTATUS
ControlDiskPrepareRecord(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision)
{
    PCONTROL_SESSION session = Disk->Session;
    KIRQL oldIrql;
    NTSTATUS result = STATUS_DEVICE_NOT_READY;

    if (session == NULL) {
        return result;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase == ControlDiskConfiguring) &&
        !Disk->ChildGone) {
        if (!Disk->PrepareDecided) {
            Disk->PrepareDecided = TRUE;
            Disk->PrepareDecision = Decision;
        }
        if (Disk->PrepareDecision == Decision) {
            result = STATUS_SUCCESS;
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    return result;
}

/*
 * Complete the pending PrepareReady request, if any, with Status. Used by the
 * create commit point after publishing (success) and by its failure branch
 * (failure), so the row never keeps a pended IOCTL.
 */
VOID
ControlDiskPrepareComplete(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status)
{
    PCONTROL_SESSION session = Disk->Session;
    WDFREQUEST request = NULL;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if (Disk->Generation == Generation) {
        request = Disk->PrepareRequest;
        Disk->PrepareRequest = NULL;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    ControlDiskCompletePrepare(request, Status);
}

/*
 * Teardown path: record a cancellation if nothing was decided and complete a
 * pended request. Works on any non-free row because the caller already
 * claimed it for removal.
 */
VOID
ControlDiskCancelPrepare(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Decision)
{
    PCONTROL_SESSION session = Disk->Session;
    WDFREQUEST request = NULL;
    NTSTATUS completeStatus = Decision;
    KIRQL oldIrql;

    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase != ControlDiskFree)) {
        if (Disk->PrepareDecided) {
            /* Keep the decision the create already made. */
            completeStatus = Disk->PrepareDecision;
        } else {
            Disk->PrepareDecided = TRUE;
            Disk->PrepareDecision = Decision;
        }
        request = Disk->PrepareRequest;
        Disk->PrepareRequest = NULL;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    ControlDiskCompletePrepare(request, completeStatus);
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

/* SCSI's PrepareReady IOCTL: store it until the create decides. */
VOID
ControlDiskPrepareArrive(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_PENDING;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        Disk->ChildGone ||
        (Session->State != ControlSessionActive)) {
        /* A stale or closed row never publishes; the request must not stay
           pended on it. */
        status = STATUS_CANCELLED;
    } else if (Disk->PrepareDecided) {
        status = Disk->PrepareDecision;
    } else if (Disk->Phase != ControlDiskConfiguring) {
        status = STATUS_CANCELLED;
    } else if (Disk->PrepareRequest != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Disk->PrepareRequest = Request;
        status = STATUS_PENDING;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (status != STATUS_PENDING) {
        WdfRequestComplete(Request, status);
    }

    /* Wake the create: the request is parked, or this arrival already has a
       definite result. */
    KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
}

static
NTSTATUS
ControlDiskConfigureUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ BOOLEAN Page,
    _In_ PVOID Section)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONFIGURE_UNIT unit;
    ULONG messageSize;
    NTSTATUS status;

    messageSize = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE +
                          sizeof(YUMEDISK_CONFIGURE_UNIT));
    buffer = ControlMessageAllocate(messageSize);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       messageSize,
                       YumeDiskCommandConfigureUnit,
                       SessionId,
                       0,
                       (ULONG)sizeof(YUMEDISK_CONFIGURE_UNIT));

    unit = (PYUMEDISK_CONFIGURE_UNIT)message->Payload;
    RtlZeroMemory(unit, sizeof(*unit));
    unit->Flags = Page ? YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE : 0;
    unit->SectorSize = Create->SectorSize;
    unit->ReadOnly = (Create->ReadOnly != 0) ? 1 : 0;
    /* The miniport stamps this into read slot events and write slot
       headers; the application validates it against its own handle. */
    unit->DiskHandle = Disk->Id;
    unit->SectorCount = Create->SectorCount;
    unit->DiskSizeBytes = Create->DiskSizeBytes;
    /* The slot path forwards zero even when the application passed a
       section it did not declare as the page path. */
    unit->MediaSection = Page ? (ULONGLONG)(ULONG_PTR)Section : 0;

    status = ControlMiniportCall(Disk, buffer, messageSize);
    ControlMessageFree(buffer);
    return status;
}

static
NTSTATUS
ControlDiskRemoveUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_REMOVE_UNIT unit;
    ULONG messageSize;
    BOOLEAN submitted = FALSE;
    NTSTATUS status;

    messageSize = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE +
                          sizeof(YUMEDISK_REMOVE_UNIT));
    buffer = ControlMessageAllocate(messageSize);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       messageSize,
                       YumeDiskCommandRemoveUnit,
                       SessionId,
                       0,
                       (ULONG)sizeof(YUMEDISK_REMOVE_UNIT));

    unit = (PYUMEDISK_REMOVE_UNIT)message->Payload;
    unit->Flags = 0;

    /*
     * RemoveUnit must not sit behind the system SRBs it is about to sweep.
     * The attached endpoint runs the teardown synchronously on this thread;
     * the StorPort IOCTL remains only for a row without a usable endpoint.
     */
    if (Disk->Session != NULL) {
        status = ControlSlotSubmitControl(Disk->Session,
                                          Disk,
                                          buffer,
                                          messageSize,
                                          &submitted);
    } else {
        status = STATUS_DEVICE_NOT_READY;
    }

    if (!submitted) {
        status = ControlMiniportCall(Disk, buffer, messageSize);
    }

    ControlMessageFree(buffer);
    return status;
}

PVOID
ControlDiskBuildForward(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;

    UNREFERENCED_PARAMETER(Disk);

    buffer = ControlMessageAllocate(InputSize);
    if (buffer == NULL) {
        return NULL;
    }

    message = ControlMessageAt(buffer);
    message->Header = Input->Header;
    message->Header.Status = 0;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;
    message->Header.SessionId = ControlSessionGetId(Session);
    /* The miniport only ever sees the adapter-local target. */
    message->Header.DiskHandle = 0;

    if (Input->Header.PayloadLength != 0) {
        RtlCopyMemory(message->Payload,
                      Input->Payload,
                      Input->Header.PayloadLength);
    }

    return buffer;
}

NTSTATUS
ControlDiskForwardSync(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize,
    _In_ WDFREQUEST Request)
{
    PCONTROL_DISK disk = NULL;
    PVOID buffer;
    PVOID output = NULL;
    size_t outputLength = 0;
    BOOLEAN responseValid = FALSE;
    BOOLEAN outputMissing = FALSE;
    BOOLEAN found = FALSE;
    ULONG responseLength = 0;
    KIRQL oldIrql;
    ULONG index;
    NTSTATUS status;

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        ControlDiskCompleteShort(Session, Request, Input, status);
        return status;
    }

    /*
     * Take a synchronous reference on the disk before the adapter is
     * touched. A removal clears Phase under the same lock and waits for
     * SyncRefs before it detaches, so the adapter cannot go away under the
     * IOCTL.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK candidate = &Session->Disks[index];

        if ((candidate->Phase != ControlDiskFree) &&
            (candidate->Id == Input->Header.DiskHandle)) {
            found = TRUE;
            if (candidate->EndpointAttached &&
                (candidate->MiniportDeviceObject != NULL) &&
                ((candidate->Phase == ControlDiskReady) ||
                 (candidate->Phase == ControlDiskStopping) ||
                 (candidate->Phase == ControlDiskEjectPending))) {
                InterlockedIncrement(&candidate->SyncRefs);
                disk = candidate;
            }
            break;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (disk == NULL) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        status = found ? STATUS_DEVICE_NOT_READY : STATUS_NOT_FOUND;
        ControlDiskCompleteShort(Session, Request, Input, status);
        return status;
    }

    buffer = ControlDiskBuildForward(Session, disk, Input, InputSize);
    if (buffer == NULL) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        if (InterlockedDecrement(&disk->SyncRefs) == 0) {
            KeSetEvent(&disk->SyncDoneEvent, IO_NO_INCREMENT, FALSE);
        }
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                                                  InputSize,
                                                  &output,
                                                  &outputLength))) {
        status = ControlMiniportSend(disk, buffer, InputSize);
        if (NT_SUCCESS(status)) {
            PSRB_IO_CONTROL control = (PSRB_IO_CONTROL)buffer;
            PYUMEDISK_MESSAGE message = ControlMessageAt(buffer);

            if ((control->Length >= (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) &&
                (control->Length <= InputSize) &&
                ((size_t)control->Length <= outputLength) &&
                (message->Header.Size >= (ULONG)YUMEDISK_MESSAGE_BASE_SIZE)) {
                message->Header.SessionId = ControlSessionGetId(Session);
                message->Header.DiskHandle = Input->Header.DiskHandle;
                RtlCopyMemory(output, message, control->Length);
                responseValid = TRUE;
                responseLength = control->Length;
            } else {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
            }
        }
    } else {
        status = STATUS_BUFFER_TOO_SMALL;
        outputMissing = TRUE;
    }

    ControlMessageFree(buffer);

    if (InterlockedDecrement(&disk->SyncRefs) == 0) {
        KeSetEvent(&disk->SyncDoneEvent, IO_NO_INCREMENT, FALSE);
    }
    ControlRuntimeReleaseInFlight(&Session->Runtime);

    if (responseValid) {
        /* The forwarded response is readable, so the IOCTL itself succeeded.
           Business status stays in Header.Status for the caller to inspect. */
        status = STATUS_SUCCESS;
        WdfRequestCompleteWithInformation(Request, status, responseLength);
    } else if (outputMissing) {
        /* Only a missing output buffer still fails the IOCTL itself. */
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
    } else {
        ControlDiskCompleteShort(Session, Request, Input, status);
    }

    return status;
}

static
VOID
ControlDiskRollback(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN Configured,
    _In_ BOOLEAN WatchSubmitted,
    _In_ BOOLEAN Published)
{
    PCONTROL_DEVICE device;
    BOOLEAN owns;
    BOOLEAN attached;
    BOOLEAN watchPending;
    BOOLEAN childDevice;
    BOOLEAN childGone;
    KIRQL oldIrql;

    device = ControlGetDeviceContext(Session->Device);

    /* A create still waiting for PrepareReady must not outlive the rollback. */
    ControlDiskCancelPrepare(Disk, Generation, STATUS_CANCELLED);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owns = (Disk->Generation == Generation) &&
           (Disk->Phase != ControlDiskFree);
    attached = Disk->EndpointAttached &&
               (Disk->MiniportDeviceObject != NULL);
    childGone = Disk->ChildGone;
    /* A vanished child cannot deliver the unit watch completion. */
    watchPending = Disk->WatchPending && !childGone;
    childDevice = (Disk->ChildDevice != NULL);
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owns) {
        return;
    }

    if (WatchSubmitted && watchPending) {
        /* RemoveUnit completes the watch; cold removal reuses that path. */
        (VOID)ControlDiskRemoveUnit(Disk, ControlSessionGetId(Session));
        KeWaitForSingleObject(&Disk->WatchEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    } else if (Configured && attached) {
        (VOID)ControlDiskRemoveUnit(Disk, ControlSessionGetId(Session));
    }

    /* No submission or synchronous command may be inside the adapter when
       the endpoint goes. */
    ControlDiskWaitSubmits(Disk);
    ControlDiskWaitSync(Disk);

    if (attached) {
        (VOID)ControlMiniportDetach(Disk, ControlSessionGetId(Session));
    }
    ControlMiniportClose(Disk);

    if (Disk->ChildReported) {
        ControlBusRemoveChild(device, Disk);

        /*
         * Only an instantiated child has a cleanup callback. A description
         * that PnP never turned into a device has nothing to wait for, and
         * waiting for it would never return.
         */
        if (childDevice) {
            KeWaitForSingleObject(&Disk->ChildGoneEvent,
                                  Executive,
                                  KernelMode,
                                  FALSE,
                                  NULL);
        }
    }

    /*
     * An unpublished row never delivered its cached records; drop them so a
     * later create of the same handle is not blocked. A published row already
     * sent its DeviceRemoved record: keep it until the application consumes it.
     */
    if (!Published) {
        ControlSessionDropPending(Session, Disk->Id);
    }

    ControlDiskRelease(Disk, Generation);
}

VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PCONTROL_DEVICE device;
    PYUMEDISK_CREATE_DISK create;
    PCONTROL_DISK disk = NULL;
    PVOID section = NULL;
    ULONG64 generation;
    BOOLEAN page;
    BOOLEAN settled;
    BOOLEAN owned;
    NTSTATUS startStatus;
    NTSTATUS status;
    KIRQL oldIrql;

    device = ControlGetDeviceContext(Session->Device);

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) {
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INVALID_PARAMETER);
        return;
    }

    create = (PYUMEDISK_CREATE_DISK)Input->Payload;

    if (Input->Header.DiskHandle == 0) {
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INVALID_PARAMETER);
        return;
    }

    if ((create->SectorSize == 0) || (create->SectorCount == 0) ||
        (create->DiskSizeBytes == 0) ||
        (create->SectorCount >
         (MAXULONG64 / (ULONGLONG)create->SectorSize)) ||
        (create->DiskSizeBytes !=
         (create->SectorCount * (ULONGLONG)create->SectorSize))) {
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INVALID_PARAMETER);
        return;
    }

    {
        ULONG nameIndex;
        BOOLEAN terminated = FALSE;

        for (nameIndex = 0;
             nameIndex < YUMEDISK_FRIENDLY_NAME_MAX_CHARS;
             nameIndex++) {
            if (create->FriendlyName[nameIndex] == L'\0') {
                terminated = TRUE;
                break;
            }
        }
        if (!terminated) {
            ControlDiskCompleteShort(Session,
                                     Request,
                                     Input,
                                     STATUS_INVALID_PARAMETER);
            return;
        }
    }

    page = ((create->Flags & YUMEDISK_CREATE_DISK_FLAG_PAGE) != 0);

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    if (ControlSessionFindDisk(Session, Input->Header.DiskHandle, NULL) != NULL) {
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_OBJECT_NAME_COLLISION);
        return;
    }

    if (page) {
        status = ControlSectionReference(create->MediaSection,
                                         create->DiskSizeBytes,
                                         (BOOLEAN)(create->ReadOnly != 0),
                                         &section);
        if (!NT_SUCCESS(status)) {
            ControlSessionEndOp(Session);
            ControlDiskCompleteShort(Session, Request, Input, status);
            return;
        }
    }

    status = ControlDiskAllocate(Session,
                                 Input->Header.DiskHandle,
                                 0,
                                 &disk);
    if (!NT_SUCCESS(status)) {
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    /* The owner token of this create transaction. Every rollback, release and
       completion compares it; a reused row cannot absorb this instance. */
    generation = disk->Generation;

    /*
     * 名字在报告子设备之前放进盘行：磁盘接口只会在 ConfigureUnit 之后
     * 出现，通知回调按 id + generation 找到这一行。空名字不挂。
     */
    RtlZeroMemory(disk->FriendlyName, sizeof(disk->FriendlyName));
    disk->NamePending = FALSE;
    if (create->FriendlyName[0] != L'\0') {
        ULONG nameIndex;

        for (nameIndex = 0;
             nameIndex < (YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1u);
             nameIndex++) {
            if (create->FriendlyName[nameIndex] == L'\0') {
                break;
            }
            disk->FriendlyName[nameIndex] = create->FriendlyName[nameIndex];
        }
        disk->FriendlyName[nameIndex] = L'\0';
        disk->NamePending = (nameIndex != 0);
    }

    /* Reporting is only valid after the bus start work item has run. */
    ControlBusWaitStarted(device);

    status = ControlBusReportChild(device, disk);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    /* No deadline: the child terminal state is delivered by PnP through the
       observer work item or the child cleanup callback. Close also settles
       this wait by failing the start. */
    KeWaitForSingleObject(&disk->StartEvent,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    settled = disk->StartSettled;
    startStatus = disk->StartStatus;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!settled || !NT_SUCCESS(startStatus)) {
        status = settled ? startStatus : STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, FALSE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    status = ControlMiniportAttach(disk,
                                   ControlSessionGetId(Session),
                                   generation);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    status = ControlDiskConfigureUnit(disk,
                                      ControlSessionGetId(Session),
                                      create,
                                      page,
                                      section);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, FALSE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    /*
     * The child start report already moved the row to Configuring. Verify the
     * row still belongs to this create before installing the watch; the unit
     * is Preparing until PrepareReady succeeds.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owned = (disk->Generation == generation) &&
            (disk->Phase == ControlDiskConfiguring) &&
            !disk->ChildGone;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owned) {
        status = STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, TRUE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    status = ControlSlotSubmitWatch(Session, disk, generation);
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation, TRUE, FALSE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    ControlSessionArmEvents(Session);

    /*
     * The CreateDisk response goes out before the unit is published: the
     * application gets the handle while SCSI is still Preparing.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owned = (disk->Generation == generation) &&
            (disk->Phase == ControlDiskConfiguring) &&
            !disk->ChildGone;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owned) {
        status = STATUS_DEVICE_NOT_READY;
        ControlDiskRollback(Session, disk, generation, TRUE, TRUE, FALSE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    ControlDiskCompleteShort(Session, Request, Input, STATUS_SUCCESS);

    /*
     * Wait for SCSI's PrepareReady request (or a definite failure result).
     * Close, child loss, rollback and row release all record their state under
     * Session->Lock and signal this event, so the state check below cannot
     * miss a producer; a spurious signal only re-waits. No timeout is used.
     */
    for (;;) {
        BOOLEAN arrived;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        arrived = (disk->Generation != generation) ||
                  disk->PrepareDecided ||
                  (disk->PrepareRequest != NULL) ||
                  disk->ChildGone ||
                  (disk->Phase != ControlDiskConfiguring);
        if (!arrived) {
            KeClearEvent(&disk->PrepareArriveEvent);
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (arrived) {
            break;
        }

        KeWaitForSingleObject(&disk->PrepareArriveEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /*
     * Commit point, in this order:
     *   1. record the success decision without releasing SCSI,
     *   2. publish Ready and deliver records cached while Configuring,
     *   3. only then complete PrepareReady with the recorded decision.
     *
     * SCSI's prepare worker advances the unit to Ready and fires a bus change
     * on this completion, so releasing it before the row is published would
     * let a concurrent removal run ahead of the create. A conflict (close
     * cancelled the handshake, child vanished, SCSI reported a failure) fails
     * the prepare request and the published create: the application already
     * has the handle, so it must see DeviceRemoved.
     */
    status = ControlDiskPrepareRecord(disk, generation, STATUS_SUCCESS);
    if (NT_SUCCESS(status)) {
        status = ControlSessionPublishReady(Session, disk, generation);
    }
    if (!NT_SUCCESS(status)) {
        ControlDiskPrepareComplete(disk, generation, status);
        ControlDiskEmitDeviceRemoved(disk, generation);
        ControlDiskRollback(Session, disk, generation, TRUE, TRUE, TRUE);
        ControlSectionRelease(section);
        ControlSessionEndOp(Session);
        return;
    }

    ControlDiskPrepareComplete(disk, generation, STATUS_SUCCESS);

    ControlSectionRelease(section);
    ControlSessionEndOp(Session);
}

NTSTATUS
ControlDiskColdRemove(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN WaitForChild,
    _In_ BOOLEAN AllowStarting)
{
    PCONTROL_SESSION session;
    PCONTROL_DEVICE device;
    CONTROL_DISK_PHASE phase;
    CONTROL_STOP_KIND stopKind;
    BOOLEAN unpublished;
    BOOLEAN attached;
    BOOLEAN watchPending;
    BOOLEAN childDevice;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    NTSTATUS status;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return STATUS_NOT_FOUND;
    }
    device = ControlGetDeviceContext(session->Device);

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    phase = Disk->Phase;
    stopKind = Disk->StopKind;

    if ((Disk->Generation != Generation) || (phase == ControlDiskFree)) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return STATUS_NOT_FOUND;
    }

    /*
     * The claim is the serialization point: one cold removal per row, and
     * only a published row (or the close sweep, which passes AllowStarting
     * and takes any non-Free row) can be taken. Starting/Configuring rows
     * belong to their create transaction.
     */
    if (!AllowStarting &&
        ((phase == ControlDiskRemoving) ||
         ((phase == ControlDiskStopping) && (stopKind == ControlStopCold)) ||
         (phase == ControlDiskStarting) ||
         (phase == ControlDiskConfiguring))) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    Disk->Phase = ControlDiskRemoving;
    Disk->StopKind = ControlStopCold;
    unpublished = (phase == ControlDiskStarting) ||
                  (phase == ControlDiskConfiguring);
    attached = Disk->EndpointAttached;
    watchPending = Disk->WatchPending;
    childDevice = (Disk->ChildDevice != NULL);
    KeReleaseSpinLock(&session->Lock, oldIrql);

    /*
     * A create still waiting for PrepareReady must not outlive the removal.
     * The row is claimed now, so this cannot cancel a handshake that another
     * transaction still owns.
     */
    ControlDiskCancelPrepare(Disk, Generation, STATUS_CANCELLED);

    ControlDiskWaitSubmits(Disk);
    ControlDiskWaitSync(Disk);

    /*
     * The child may have vanished while the claim waited. Re-read the
     * endpoint: a vanished adapter has nothing to stop or detach.
     */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    attached = Disk->EndpointAttached &&
               (Disk->MiniportDeviceObject != NULL);
    /* A vanished child cannot deliver the unit watch completion. */
    watchPending = Disk->WatchPending && !Disk->ChildGone;
    childDevice = (Disk->ChildDevice != NULL);
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (attached) {
        status = ControlDiskRemoveUnit(Disk, ControlSessionGetId(session));
        if (NT_SUCCESS(firstFailure) && !NT_SUCCESS(status) &&
            (Disk->MiniportDeviceObject != NULL)) {
            firstFailure = status;
        }
    }

    if (watchPending) {
        /* RemoveUnit completes the unit watch; the miniport owns that
           completion and there is no fallback deadline here. */
        KeWaitForSingleObject(&Disk->WatchEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    if (attached) {
        status = ControlMiniportDetach(Disk, ControlSessionGetId(session));
        if (NT_SUCCESS(firstFailure) && !NT_SUCCESS(status) &&
            (Disk->MiniportDeviceObject != NULL)) {
            firstFailure = status;
        }
    }
    ControlMiniportClose(Disk);

    /*
     * The endpoint is closed, so the miniport can no longer touch this disk's
     * slot buffers. Complete any application requests still parked on the
     * disk before asking PnP to remove the child; a killed application never
     * cancelled them itself and the child removal would wait on them.
     */
    ControlRuntimeRevokeDiskSlots(session, Disk, Generation);

    ControlBusRemoveChild(device, Disk);

    /* Only an instantiated child has a cleanup callback to wait for. */
    if (WaitForChild && childDevice) {
        KeWaitForSingleObject(&Disk->ChildGoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /* An unpublished row never delivered its cached records; drop them so a
       later create of the same handle is not blocked by a record the
       application can never receive. */
    if (unpublished) {
        ControlSessionDropPending(session, Disk->Id);
    }

    ControlDiskRelease(Disk, Generation);
    return firstFailure;
}

VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_REMOVE_DISK remove;
    PCONTROL_DISK disk;
    ULONG64 generation;
    NTSTATUS status;

    if (Input->Header.PayloadLength < sizeof(YUMEDISK_REMOVE_DISK)) {
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INVALID_PARAMETER);
        return;
    }

    remove = (PYUMEDISK_REMOVE_DISK)Input->Payload;
    if ((Input->Header.DiskHandle == 0) ||
        (Input->Header.DiskHandle != remove->DiskHandle)) {
        ControlDiskCompleteShort(Session,
                                 Request,
                                 Input,
                                 STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlDiskCompleteShort(Session, Request, Input, status);
        return;
    }

    disk = ControlSessionFindDisk(Session, remove->DiskHandle, &generation);
    if (disk == NULL) {
        ControlSessionEndOp(Session);
        ControlDiskCompleteShort(Session, Request, Input, STATUS_NOT_FOUND);
        return;
    }

    /*
     * A Ready, EjectPending or safe-ejecting disk is cold-removed; an
     * ejecting disk abandons its drain and the system SRB fails with it.
     * Starting/Configuring, already-removing and already-cold-removing disks
     * are busy.
     */
    status = ControlDiskColdRemove(disk, generation, TRUE, FALSE);

    ControlSessionEndOp(Session);

    ControlDiskCompleteShort(Session, Request, Input, status);
}

VOID
ControlDiskFinalizeEject(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    PCONTROL_DEVICE device;
    CONTROL_STOP_KIND stopKind;
    BOOLEAN attached = FALSE;
    BOOLEAN childDevice = FALSE;
    BOOLEAN claimed = FALSE;
    NTSTATUS status;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    stopKind = Disk->StopKind;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    /*
     * The adapter can also stop without any command from this driver: a PnP
     * remove/disable of the child adapter. The miniport then completes the
     * armed UnitWatch with an error; that is the only notification a bus
     * driver gets, so it is routed here as an external removal.
     */
    if (stopKind == ControlStopExternal) {
        ControlDiskFinalizeExternal(Disk, Generation);
        return;
    }

    device = ControlGetDeviceContext(session->Device);

    status = ControlSessionBeginOp(session);
    if (!NT_SUCCESS(status)) {
        /* Closing or closed: the close path owns the disk now. */
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        ((Disk->Phase == ControlDiskStopping) ||
         (Disk->Phase == ControlDiskEjectPending)) &&
        (Disk->StopKind == ControlStopEject) &&
        !Disk->WatchPending &&
        NT_SUCCESS(Disk->WatchStatus)) {
        Disk->Phase = ControlDiskRemoving;
        attached = Disk->EndpointAttached;
        childDevice = (Disk->ChildDevice != NULL);
        claimed = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (!claimed) {
        ControlSessionEndOp(session);
        return;
    }

    ControlDiskWaitSubmits(Disk);
    ControlDiskWaitSync(Disk);

    if (attached) {
        (VOID)ControlMiniportDetach(Disk, ControlSessionGetId(session));
    }
    ControlMiniportClose(Disk);

    /*
     * The successful StopResponse moved the eject into cold-removal
     * semantics: the application already handed over its staging records.
     * With the endpoint closed, complete this disk's remaining slot owners
     * before the DeviceRemoved event and child removal. Before the ack nothing
     * is cancelled here; a failed or timed-out eject keeps the device.
     */
    ControlRuntimeRevokeDiskSlots(session, Disk, Generation);

    /* The application hears about the removal before the child device is
       gone, so the volume stack cannot delay the event. */
    ControlDiskEmitDeviceRemoved(Disk, Generation);

    ControlBusRemoveChild(device, Disk);

    if (childDevice) {
        KeWaitForSingleObject(&Disk->ChildGoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    ControlDiskRelease(Disk, Generation);

    ControlSessionEndOp(session);
}

VOID
ControlDiskFinalizeExternal(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    PCONTROL_DEVICE device;
    BOOLEAN claimed = FALSE;
    NTSTATUS status;
    KIRQL oldIrql;

    session = Disk->Session;
    if (session == NULL) {
        return;
    }
    device = ControlGetDeviceContext(session->Device);

    status = ControlSessionBeginTeardownOp(session);
    if (!NT_SUCCESS(status)) {
        /* Closing or closed: the close path owns the disk now. */
        return;
    }

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) &&
        (Disk->Phase == ControlDiskRemoving) &&
        (Disk->StopKind == ControlStopExternal)) {
        claimed = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (!claimed) {
        ControlSessionEndOp(session);
        return;
    }

    ControlDiskWaitSubmits(Disk);
    ControlDiskWaitSync(Disk);

    /* The adapter is already gone; only the device object reference is
       dropped. No detach or unit stop can be sent. */
    ControlMiniportClose(Disk);

    /* The application hears about the removal before the child description
       is dropped, same order as the eject path. */
    ControlDiskEmitDeviceRemoved(Disk, Generation);

    ControlBusRemoveChild(device, Disk);
    ControlDiskRelease(Disk, Generation);

    ControlSessionEndOp(session);
}
