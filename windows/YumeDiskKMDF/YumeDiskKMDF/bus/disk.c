/*++
    bus/disk.c - per-disk node: transaction order, routing entry points and
    the single teardown pipeline.

    The node owns the child device, the adapter endpoint, the unit watch and
    the DeviceRemoved record it may generate. The session owns the table and
    the id. All removal paths share BeginTeardown and FinishTeardown. A sweep
    begins every removal before waiting for child cleanup. Miniport calls and
    PnP waits run outside the session lock.
--*/

#include "../control/message.h"
#include "../control/media/section.h"
#include "../session/event.h"
#include "../session/session.h"
#include "../transport/miniport.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "bus.h"
#include "disk.h"

/* One work item per row. Its pending generation is consumed under Session->Lock. */
typedef struct _CONTROL_DISK_WORK {
    PCONTROL_DISK Disk;
    ULONG64 Generation;
} CONTROL_DISK_WORK, *PCONTROL_DISK_WORK;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CONTROL_DISK_WORK, ControlGetDiskWorkContext)
static EVT_WDF_WORKITEM ControlEvtDiskFinalizeWorkItem;

NTSTATUS
ControlDiskInitialize(_Inout_ PCONTROL_DISK Disk, _In_ PCONTROL_SESSION Session,
                      _In_ WDFFILEOBJECT FileObject)
{
    WDF_WORKITEM_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status;

    /* The session zeroes the whole table before initializing any row. */
    Disk->Session = Session;
    ControlDrainInitialize(&Disk->SubmitRefs, &Session->Lock);
    ControlDrainInitialize(&Disk->SlotRefs, &Session->Runtime.Lock);
    KeInitializeEvent(&Disk->ChildGoneEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Disk->StartEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Disk->PrepareArriveEvent, NotificationEvent, FALSE);

    WDF_WORKITEM_CONFIG_INIT(&config, ControlEvtDiskFinalizeWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_DISK_WORK);
    attributes.ParentObject = FileObject;
    status = WdfWorkItemCreate(&config, &attributes, &Disk->FinalizeWorkItem);
    if (NT_SUCCESS(status)) {
        ControlGetDiskWorkContext(Disk->FinalizeWorkItem)->Disk = Disk;
    }
    return status;
}

static VOID
ControlDiskQueueFinalizeLocked(_In_ PCONTROL_DISK Disk)
{
    ControlGetDiskWorkContext(Disk->FinalizeWorkItem)->Generation = Disk->Generation;
    WdfWorkItemEnqueue(Disk->FinalizeWorkItem);
}

VOID
ControlDiskExternalRemovalLocked(_Inout_ PCONTROL_DISK Disk)
{
    NT_ASSERT(ControlDiskIsPublishedLocked(Disk));
    Disk->Phase = ControlDiskRemoving;
    Disk->StopKind = ControlStopExternal;
    ControlDiskQueueFinalizeLocked(Disk);
}

VOID
ControlDiskWatchComplete(_Inout_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                         _In_ NTSTATUS Status)
{
    PCONTROL_SESSION session = Disk->Session;
    KIRQL oldIrql;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if (Disk->Generation == Generation) {
        Disk->WatchPending = FALSE;
        if (Disk->Phase == ControlDiskConfiguring) {
            /* A failed send has no PrepareReady IRP. Preserve its cause for
               the create owner; a pending IRP still belongs to rollback. */
            if (!NT_SUCCESS(Status) && Disk->PrepareRequest == NULL &&
                Disk->PrepareDecision == STATUS_PENDING) {
                Disk->PrepareDecision = Status;
            }
            KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
        } else if (ControlDiskIsPublishedLocked(Disk)) {
            /* The only successful stop of a live unit is a committed eject.
               A refused or timed-out attempt keeps Watch pending. */
            Disk->Phase = ControlDiskRemoving;
            Disk->StopKind = NT_SUCCESS(Status) ? ControlStopEject : ControlStopExternal;
            ControlDiskQueueFinalizeLocked(Disk);
        }
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
}

/* Check the id and claim a free row atomically. A cached removal still owns
   its id until the application consumes it. Close checks starting rows under
   the same lock, so it cannot miss a newly admitted create. */
static NTSTATUS
ControlDiskAllocate(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _In_reads_(NameLength + 1) const WCHAR *Name,
    _In_ ULONG NameLength,
    _Out_ PCONTROL_DISK *Disk)
{
    KIRQL oldIrql;
    NTSTATUS status;
    ULONG index;
    PCONTROL_DEVICE device = ControlGetDeviceContext(Session->Device);

    *Disk = NULL;
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        status = ControlSessionStateStatus(Session->State);
    } else if (Session->PowerPaused) {
        status = STATUS_DEVICE_BUSY;
    } else if (ControlSessionFindDiskLocked(Session, DiskId) != NULL) {
        status = STATUS_OBJECT_NAME_COLLISION;
    } else if (ControlSessionPendingEventLocked(Session, DiskId)) {
        status = STATUS_DELETE_PENDING;
    } else {
        status = STATUS_INSUFFICIENT_RESOURCES;
        for (index = 0; index < CONTROL_MAX_DISKS; ++index) {
            PCONTROL_DISK disk = &Session->Disks[index];
            if (disk->Phase != ControlDiskFree) {
                continue;
            }
            NT_ASSERT(disk->Generation == 0 && disk->SubmitRefs.Count == 0);
            disk->Id = DiskId;
            do {
                disk->Generation = (ULONG64)InterlockedIncrement64(&device->NextGeneration);
            } while (disk->Generation == 0);
            RtlCopyMemory(disk->FriendlyName, Name, (NameLength + 1) * sizeof(WCHAR));
            disk->StartStatus = STATUS_PENDING;
            disk->PrepareDecision = STATUS_PENDING;
            KeClearEvent(&disk->ChildGoneEvent);
            KeClearEvent(&disk->StartEvent);
            KeClearEvent(&disk->PrepareArriveEvent);
            disk->Phase = ControlDiskStarting;
            *Disk = disk;
            status = STATUS_SUCCESS;
            break;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    return status;
}

static VOID
ControlDiskRelease(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session = Disk->Session;
    WDFREQUEST prepare;
    KIRQL oldIrql;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) || (Generation == 0)) {
        KeReleaseSpinLock(&session->Lock, oldIrql);
        return;
    }
    NT_ASSERT(Disk->Phase == ControlDiskRemoving && Disk->SubmitRefs.Count == 0);
    NT_ASSERT(Disk->SlotRefs.Count == 0);
    NT_ASSERT(Disk->MiniportDeviceObject == NULL && !ControlDiskHasEndpointLocked(Disk));

    /* Release owns the reset. The next create only supplies the new identity,
       name and pending decisions. Never reinitialize a dispatcher object. */
    prepare = Disk->PrepareRequest;
    Disk->PrepareRequest = NULL;
    Disk->Id = 0;
    Disk->Generation = 0;
    Disk->StopKind = ControlStopNone;
    RtlZeroMemory(Disk->FriendlyName, sizeof(Disk->FriendlyName));
    Disk->ChildDevice = NULL;
    Disk->ChildPdo = NULL;
    Disk->ChildListed = FALSE;
    Disk->ChildGone = FALSE;
    Disk->WatchPending = FALSE;
    NT_ASSERT(Disk->Stop == NULL);
    Disk->Phase = ControlDiskFree;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    if (prepare != NULL) {
        WdfRequestComplete(prepare, STATUS_CANCELLED);
    }
}

static VOID
ControlDiskEmitDeviceRemoved(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session;
    YUMEDISK_DISK_EVENT record;
    ULONG diskId = 0;
    KIRQL oldIrql;

    session = Disk->Session;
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
    } else if (Disk->PrepareDecision != STATUS_PENDING) {
        status = Disk->PrepareDecision;
    } else if (Disk->Phase != ControlDiskConfiguring) {
        status = STATUS_CANCELLED;
    } else if (Disk->PrepareRequest != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Disk->PrepareRequest = Request;
        status = STATUS_PENDING;
        KeSetEvent(&Disk->PrepareArriveEvent, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (status != STATUS_PENDING) {
        WdfRequestComplete(Request, status);
    }
}

static
NTSTATUS
ControlDiskConfigureUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ BOOLEAN Page,
    _In_ PVOID Section)
{
    YUMEDISK_CONFIGURE_UNIT unit;

    RtlZeroMemory(&unit, sizeof(unit));
    unit.Flags = Page ? YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE : 0;
    unit.StopRoutine = (UINT64)(ULONG_PTR)ControlSessionRequestStop;
    unit.StopCompleteRoutine = (UINT64)(ULONG_PTR)ControlSessionCompleteStop;
    unit.StopContext = (UINT64)(ULONG_PTR)Disk;
    unit.Generation = Generation;
    unit.SectorSize = Create->SectorSize;
    unit.ReadOnly = (Create->ReadOnly != 0) ? 1 : 0;
    /* The miniport stamps this into read slot events and write slot
       headers; the application validates it against its own handle. */
    unit.DiskHandle = Disk->Id;
    unit.SectorCount = Create->SectorCount;
    unit.DiskSizeBytes = Create->DiskSizeBytes;
    /* The slot path forwards zero even when the application passed a
       section it did not declare as the page path. */
    unit.MediaSection = Page ? (ULONGLONG)(ULONG_PTR)Section : 0;

    return ControlSlotSubmitControl(Disk, Generation, YumeDiskCommandConfigureUnit,
                                    &unit, sizeof(unit));
}

static NTSTATUS
ControlDiskRemoveUnit(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation)
{
    YUMEDISK_REMOVE_UNIT unit = {0};

    /* Stop directly, without queuing behind the SRBs this call must sweep. */
    return ControlSlotSubmitControl(Disk, Generation, YumeDiskCommandRemoveUnit,
                                    &unit, sizeof(unit));
}

static
NTSTATUS
ControlDiskDetachUnit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    YUMEDISK_CONTROL_ENDPOINT endpoint;

    RtlZeroMemory(&endpoint, sizeof(endpoint));
    endpoint.Size = (ULONG)sizeof(endpoint);

    /*
     * 撤端点必须在释放 StorPort 设备对象引用之前。单元已由 RemoveUnit、
     * 安全弹出或适配器停止收尾。
     *
     * 保留真实返回状态，只有确认解绑才允许脱离 PDO 的清理等待。
     */
    return ControlSlotSubmitControl(Disk, Generation, YumeDiskCommandDetachControl,
                                    &endpoint, sizeof(endpoint));
}

PVOID
ControlDiskBuildForward(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;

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

VOID
ControlDiskForwardSync(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ WDFREQUEST Request,
    _In_ PVOID Output)
{
    NTSTATUS status = ControlRuntimeAdmitInFlight(Session);
    if (NT_SUCCESS(status)) {
        ULONG64 generation;
        PCONTROL_DISK disk = ControlSessionFindDisk(Session, Input->Header.DiskHandle, &generation);
        status = (disk != NULL) ? ControlSlotForwardControl(disk, generation, Input)
                                : STATUS_NOT_FOUND;
        ControlRuntimeReleaseInFlight(&Session->Runtime);
    }
    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
}

/* Removing owns this generation until Finish. Stop and detach stay ordered.
   Slot completion and any fallback PDO waits can overlap other disks. */
typedef struct _CONTROL_REMOVAL {
    PCONTROL_DISK Disk;
    ULONG64 Generation;
    BOOLEAN WaitChild;
    BOOLEAN Detached;
} CONTROL_REMOVAL;

static NTSTATUS
ControlDiskBeginTeardown(_Inout_ CONTROL_REMOVAL *Removal)
{
    PCONTROL_DISK disk = Removal->Disk;
    PCONTROL_SESSION session = disk->Session;
    ULONG64 generation = Removal->Generation;
    BOOLEAN cold, attached;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    KIRQL oldIrql;

    ControlDrainWait(&disk->SubmitRefs);
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    NT_ASSERT(disk->Generation == generation && disk->Phase == ControlDiskRemoving);
    cold = disk->StopKind == ControlStopCold;
    attached = ControlDiskHasEndpointLocked(disk) && (disk->MiniportDeviceObject != NULL) && !disk->ChildGone;
    /* Only a confirmed media stop AND endpoint detach permit early rundown.
       A disappearing miniport may still own a reverse callback. */
    Removal->WaitChild = disk->ChildDevice != NULL && !disk->ChildGone;
    /* No endpoint was given to KMDF: the miniport never obtained a
       ConfigureUnit callback or any host media to release. */
    Removal->Detached = disk->MiniportDeviceObject == NULL;
    KeReleaseSpinLock(&session->Lock, oldIrql);

    /* RemoveUnit stops the media synchronously. Watch is a slot, so the
       same completion drain covers it even when adapter stop won the race. */
    if (attached) {
        NTSTATUS detach;
        if (cold) {
            firstFailure = ControlDiskRemoveUnit(disk, generation);
        }
        detach = ControlDiskDetachUnit(disk, generation);
        Removal->Detached = firstFailure == STATUS_SUCCESS && detach == STATUS_SUCCESS;
        if (NT_SUCCESS(firstFailure) && detach != STATUS_DEVICE_NOT_READY) {
            firstFailure = detach;
        }
    }
    ControlMiniportClose(disk);
    if (!cold) {
        ControlDiskEmitDeviceRemoved(disk, generation);
    }
    ControlBusRemoveChild(disk, generation);
    return firstFailure;
}

static VOID
ControlDiskFinishTeardown(_In_ const CONTROL_REMOVAL *Removal)
{
    PCONTROL_DISK disk = Removal->Disk;
    if (Removal->WaitChild) {
        /* PDO lifetime belongs to Device->ChildSlots, not the file. A
           concurrent close also interrupts an already waiting transaction.
           Never shorten the fallback when media quiescence is unconfirmed. */
        PVOID events[] = { &disk->ChildGoneEvent, &disk->Session->CloseStarted };
        (VOID)KeWaitForMultipleObjects(Removal->Detached ? 2 : 1, events, WaitAny,
                                       Executive, KernelMode, FALSE, NULL, NULL);
    }
    /* A retired batch may still be writing its result outside the SCSI
       lock. Only the final completion
       (including a cancel callback) can give the slot back. */
    ControlDrainWait(&disk->SlotRefs);
    ControlDiskRelease(disk, Removal->Generation);
}

static NTSTATUS
ControlDiskTeardown(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation)
{
    CONTROL_REMOVAL removal = {Disk, Generation, FALSE, FALSE};
    NTSTATUS status = ControlDiskBeginTeardown(&removal);
    ControlDiskFinishTeardown(&removal);
    return status;
}

/* Session->Lock. The caller owns the row or has checked that it is published. */
static VOID
ControlDiskClaimColdLocked(_In_ PCONTROL_DISK Disk)
{
    Disk->Phase = ControlDiskRemoving;
    Disk->StopKind = ControlStopCold;
}

NTSTATUS
ControlDiskRemoveAll(_In_ PCONTROL_SESSION Session, _In_ BOOLEAN Closing)
{
    CONTROL_REMOVAL removals[CONTROL_MAX_DISKS] = {0};
    ULONG count = 0;
    ULONG index;
    KIRQL oldIrql;
    NTSTATUS failure = STATUS_SUCCESS;

    /* Close has drained ControlOps and inherits every remaining row, including
       an external stop whose finalize work item lost admission to close. */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (!Closing) {
        /* Never let the host retire its whole table after a partial sweep.
           AppKernel retries BUSY with the lifecycle gate held. */
        for (index = 0; index < CONTROL_MAX_DISKS; ++index) {
            PCONTROL_DISK disk = &Session->Disks[index];
            if (disk->Phase != ControlDiskFree && !ControlDiskIsPublishedLocked(disk)) {
                KeReleaseSpinLock(&Session->Lock, oldIrql);
                return STATUS_DEVICE_BUSY;
            }
        }
    }
    for (index = 0; index < CONTROL_MAX_DISKS; ++index) {
        PCONTROL_DISK disk = &Session->Disks[index];
        if (disk->Phase != ControlDiskFree) {
            CONTROL_REMOVAL *removal = &removals[count++];
            removal->Disk = disk;
            removal->Generation = disk->Generation;
            ControlDiskClaimColdLocked(disk);
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    for (index = 0; index < count; ++index) {
        NTSTATUS status = ControlDiskBeginTeardown(&removals[index]);
        if (NT_SUCCESS(failure) && !NT_SUCCESS(status) &&
            (status != STATUS_DEVICE_BUSY) && (status != STATUS_NOT_FOUND)) {
            failure = status;
        }
    }
    for (index = 0; index < count; ++index) {
        ControlDiskFinishTeardown(&removals[index]);
    }
    return failure;
}

/* No successful response has escaped: discard cached events on rollback. */
static VOID
ControlDiskRollback(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    WDFREQUEST prepare;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Disk->Generation != Generation ||
        (Disk->Phase != ControlDiskStarting && Disk->Phase != ControlDiskConfiguring)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return;
    }
    /* A power or close interruption may have already settled the decision.
       Take the request exactly once, before stopping the miniport worker. */
    if (Disk->PrepareDecision == STATUS_PENDING) Disk->PrepareDecision = STATUS_CANCELLED;
    prepare = Disk->PrepareRequest;
    Disk->PrepareRequest = NULL;
    ControlDiskClaimColdLocked(Disk);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    if (prepare != NULL) WdfRequestComplete(prepare, STATUS_CANCELLED);

    (VOID)ControlDiskTeardown(Disk, Generation);
}

static
BOOLEAN
ControlDiskValidateCreate(
    _In_ const YUMEDISK_MESSAGE *Input,
    _Out_ PULONG NameLength)
{
    const YUMEDISK_CREATE_DISK *create;
    ULONG index;

    if ((Input->Header.PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) ||
        (Input->Header.DiskHandle == 0)) {
        return FALSE;
    }
    create = (const YUMEDISK_CREATE_DISK *)Input->Payload;
    if ((create->SectorSize == 0) || (create->SectorCount == 0) ||
        (create->SectorCount > MAXULONG64 / create->SectorSize) ||
        (create->DiskSizeBytes != create->SectorCount * (ULONGLONG)create->SectorSize)) {
        return FALSE;
    }
    if ((create->Flags & ~YUMEDISK_CREATE_DISK_FLAG_PAGE) != 0) {
        return FALSE;
    }
    if (!(create->Flags & YUMEDISK_CREATE_DISK_FLAG_PAGE) &&
        ((create->WriteSlotBytes < create->SectorSize) ||
         (create->WriteSlotBytes % create->SectorSize != 0) ||
         (YUMEDISK_SMALL_WRITE_BYTES % create->SectorSize != 0))) {
        return FALSE;
    }
    for (index = 0; index < YUMEDISK_FRIENDLY_NAME_MAX_CHARS; index++) {
        if (create->FriendlyName[index] == L'\0') {
            *NameLength = index;
            return TRUE;
        }
    }
    return FALSE;
}

static
BOOLEAN
ControlDiskOwnsConfiguration(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    KIRQL oldIrql;
    BOOLEAN owned;

    KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
    owned = (Disk->Generation == Generation) &&
            (Disk->Phase == ControlDiskConfiguring) && !Disk->ChildGone &&
            Disk->PrepareDecision == STATUS_PENDING;
    KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
    return owned;
}

/* A missing miniport or a failed report transport has no callback to
   settle StartEvent. Bound just the start handshake, never user I/O. */
#define CONTROL_CHILD_HANDSHAKE_MS 30000u
static
NTSTATUS
ControlDiskStartChild(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session = Disk->Session;
    PCONTROL_DEVICE device = ControlGetDeviceContext(session->Device);
    NTSTATUS status;
    KIRQL oldIrql;

    LARGE_INTEGER timeout;
    timeout.QuadPart = WDF_REL_TIMEOUT_IN_MS(CONTROL_CHILD_HANDSHAKE_MS);
    status = ControlBusReportChild(device, Disk);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = KeWaitForSingleObject(&Disk->StartEvent, Executive, KernelMode, FALSE, &timeout);

    /* The child report installs the endpoint before signalling StartEvent. */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if (status == STATUS_TIMEOUT && Disk->StartStatus == STATUS_PENDING &&
        Disk->Generation == Generation && Disk->Phase == ControlDiskStarting) {
        Disk->StartStatus = STATUS_IO_TIMEOUT;
    }
    status = Disk->StartStatus;
    if ((status == STATUS_PENDING) ||
        (NT_SUCCESS(status) &&
         ((Disk->Generation != Generation) || (Disk->Phase != ControlDiskConfiguring) ||
          Disk->ChildGone || !ControlDiskHasEndpointLocked(Disk)))) {
        status = STATUS_DEVICE_NOT_READY;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
    return status;
}

/* Before the response, failure only rolls back the unpublished row. */
static
NTSTATUS
ControlDiskPrepareChild(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ const YUMEDISK_CREATE_DISK *Create,
    _In_ BOOLEAN Page,
    _In_opt_ PVOID Section)
{
    NTSTATUS status;

    status = ControlDiskStartChild(Disk, Generation);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = ControlDiskConfigureUnit(Disk, Generation, Create, Page, Section);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!ControlDiskOwnsConfiguration(Disk, Generation)) {
        return STATUS_DEVICE_NOT_READY;
    }
    status = ControlSlotSubmitWatch(Disk->Session, Disk, Generation);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return ControlDiskOwnsConfiguration(Disk, Generation)
        ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    PYUMEDISK_CREATE_DISK create;
    PCONTROL_DISK disk;
    PVOID section = NULL;
    ULONG64 generation;
    ULONG nameLength;
    BOOLEAN page;
    NTSTATUS status;

    if (!ControlDiskValidateCreate(Input, &nameLength)) {
        status = STATUS_INVALID_PARAMETER;
        goto reject;
    }
    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        goto reject;
    }
    if (ControlSessionFindDisk(Session, Input->Header.DiskHandle, NULL) != NULL) {
        status = STATUS_OBJECT_NAME_COLLISION;
        goto fail;
    }

    create = (PYUMEDISK_CREATE_DISK)Input->Payload;
    page = ((create->Flags & YUMEDISK_CREATE_DISK_FLAG_PAGE) != 0);
    if (page) {
        status = ControlSectionReference(create->MediaSection, create->DiskSizeBytes,
                                         (BOOLEAN)(create->ReadOnly != 0), &section);
        if (!NT_SUCCESS(status)) {
            goto fail;
        }
    }
    status = ControlDiskAllocate(Session, Input->Header.DiskHandle,
                                 create->FriendlyName, nameLength, &disk);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    generation = disk->Generation;

    status = ControlDiskPrepareChild(disk, generation, create, page, section);
    if (NT_SUCCESS(status)) {
        /* One notification per row generation. Arrival, cancellation,
           child loss and premature Watch completion all signal it. The
           create owner alone releases the row, so no wakeup can be lost. */
        LARGE_INTEGER timeout;
        timeout.QuadPart = WDF_REL_TIMEOUT_IN_MS(CONTROL_CHILD_HANDSHAKE_MS);
        status = KeWaitForSingleObject(&disk->PrepareArriveEvent, Executive, KernelMode, FALSE, &timeout);
        status = status == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT
                                          : ControlSessionPublishReady(Session, disk, generation);
    }
    if (!NT_SUCCESS(status)) {
        ControlDiskRollback(Session, disk, generation);
        goto fail;
    }

    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, STATUS_SUCCESS);
    ControlSectionRelease(section);
    ControlSessionEndOp(Session);
    return;

fail:
    ControlSectionRelease(section);
    ControlSessionEndOp(Session);
reject:
    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
}

static NTSTATUS
ControlDiskColdRemove(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation)
{
    PCONTROL_SESSION session = Disk->Session;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) || (Disk->Phase == ControlDiskFree)) {
        status = STATUS_NOT_FOUND;
    } else if (!ControlDiskIsPublishedLocked(Disk)) {
        status = STATUS_DEVICE_BUSY;
    } else {
        ControlDiskClaimColdLocked(Disk);
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return ControlDiskTeardown(Disk, Generation);
}

VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    PYUMEDISK_REMOVE_DISK remove;
    PCONTROL_DISK disk;
    ULONG64 generation;
    NTSTATUS status;

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_REMOVE_DISK)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    remove = (PYUMEDISK_REMOVE_DISK)Input->Payload;
    if ((Input->Header.DiskHandle == 0) ||
        (Input->Header.DiskHandle != remove->DiskHandle) || remove->Flags) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    TRUE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
        return;
    }

    disk = ControlSessionFindDisk(Session, remove->DiskHandle, &generation);
    if (disk == NULL) {
        ControlSessionEndOp(Session);
        ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, STATUS_NOT_FOUND);
        return;
    }

    /* Cold removal can also take over an in-progress eject. */
    status = ControlDiskColdRemove(disk, generation);

    ControlSessionEndOp(Session);

    ControlMessageCompleteShort(Session, Request, Input, Output, TRUE, status);
}

static VOID
ControlEvtDiskFinalizeWorkItem(_In_ WDFWORKITEM WorkItem)
{
    PCONTROL_DISK_WORK work = ControlGetDiskWorkContext(WorkItem);
    PCONTROL_DISK disk = work->Disk;
    PCONTROL_SESSION session = disk->Session;
    ULONG64 generation;
    BOOLEAN external, claimed = FALSE;
    KIRQL oldIrql;

    /* Watch and child cleanup can queue the same item. Consume its generation,
       claim the row and enter ControlOps in one critical section. */
    KeAcquireSpinLock(&session->Lock, &oldIrql);
    generation = work->Generation;
    work->Generation = 0;
    external = disk->StopKind == ControlStopExternal;
    if (generation != 0 && disk->Generation == generation && disk->Phase == ControlDiskRemoving &&
        (external || disk->StopKind == ControlStopEject) &&
        NT_SUCCESS(ControlSessionBeginOpLocked(session, external))) {
        claimed = TRUE;
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
    if (claimed) {
        (VOID)ControlDiskTeardown(disk, generation);
        ControlSessionEndOp(session);
    }
}
