/* Session event cache, application request and miniport event slots.
   Publication and delivery use Session->Lock so events never expose a disk
   before the create transaction commits it. */
#include "../bus/disk.h"
#include "../control/message.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "event.h"
#include "session.h"

/* ------------------------------------------------------------------ */
/* Pending lifecycle records                                          */
/* ------------------------------------------------------------------ */

/* Caller holds Session->Lock. */
static
CONTROL_EVENT_PENDING_ENTRY *
ControlSessionPendingFindLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId)
{
    ULONG index;

    for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; index++) {
        if (Session->EventPending[index].Used &&
            (Session->EventPending[index].DiskId == DiskId)) {
            return &Session->EventPending[index];
        }
    }

    return NULL;
}

BOOLEAN
ControlSessionPendingEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId)
{
    CONTROL_EVENT_PENDING_ENTRY *entry;

    entry = ControlSessionPendingFindLocked(Session, DiskId);
    return (entry != NULL) && (entry->StopRequest || entry->DeviceRemoved);
}

/* Caller holds Session->Lock. FALSE means the table is full: the caller marks
   the session broken instead of dropping the record silently. */
static
BOOLEAN
ControlSessionCacheEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    CONTROL_EVENT_PENDING_ENTRY *entry;
    ULONG index;
    ULONG freeIndex = CONTROL_EVENT_PENDING_SIZE;

    if ((Record->EventKind != (UINT32)YumeDiskDiskEventStopRequest) &&
        (Record->EventKind != (UINT32)YumeDiskDiskEventDeviceRemoved)) {
        return TRUE;
    }

    entry = ControlSessionPendingFindLocked(Session, Record->DiskHandle);
    if (entry == NULL) {
        for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; index++) {
            if (!Session->EventPending[index].Used) {
                freeIndex = index;
                break;
            }
        }
        if (freeIndex == CONTROL_EVENT_PENDING_SIZE) {
            return FALSE;
        }

        entry = &Session->EventPending[freeIndex];
        RtlZeroMemory(entry, sizeof(*entry));
        entry->Used = TRUE;
        entry->DiskId = Record->DiskHandle;
    }

    if (Record->EventKind == (UINT32)YumeDiskDiskEventStopRequest) {
        /*
         * A newer attempt replaces the record: the application must ack the
         * attempt number the driver is waiting for. The attempt number is
         * carried in Flags and never dropped.
         */
        if (!entry->StopRequest ||
            (entry->StopRecord.Flags != Record->Flags)) {
            entry->StopRecord = *Record;
        }
        entry->StopRequest = TRUE;
    } else {
        entry->RemovedRecord = *Record;
        entry->DeviceRemoved = TRUE;
    }

    return TRUE;
}

static VOID
ControlSessionClearEventLocked(_In_ PCONTROL_SESSION Session)
{
    Session->EventRequest = NULL;
    Session->EventVa = NULL;
}

static EVT_WDF_REQUEST_CANCEL ControlSessionCancelEvent;

static VOID
ControlSessionCancelEvent(_In_ WDFREQUEST Request)
{
    PCONTROL_SESSION session = ControlGetSessionContext(WdfRequestGetFileObject(Request));
    KIRQL oldIrql;

    KeAcquireSpinLock(&session->Lock, &oldIrql);
    /* A failed unmark may already have vacated the slot for another post. */
    if (session->EventRequest == Request) {
        ControlSessionClearEventLocked(session);
    }
    KeReleaseSpinLock(&session->Lock, oldIrql);
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* Session->Lock. Only a successful unmark transfers the output mapping and
   completion to the caller. Otherwise the cancel callback owns the request. */
static WDFREQUEST
ControlSessionClaimEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_opt_ const YUMEDISK_DISK_EVENT *Record)
{
    WDFREQUEST request = Session->EventRequest;
    PVOID output = Session->EventVa;

    if (request == NULL) {
        return NULL;
    }
    ControlSessionClearEventLocked(Session);
    if (!NT_SUCCESS(WdfRequestUnmarkCancelable(request))) {
        return NULL;
    }
    if (Record != NULL) {
        RtlCopyMemory(output, Record, sizeof(*Record));
    }
    return request;
}

static WDFREQUEST
ControlSessionBreakLocked(_In_ PCONTROL_SESSION Session)
{
    if (Session->State == ControlSessionActive) {
        Session->State = ControlSessionBroken;
    }
    return ControlSessionClaimEventLocked(Session, NULL);
}

/* Deliver StopRequest before DeviceRemoved. A cancelled post consumes neither. */
static WDFREQUEST
ControlSessionMatchEntryLocked(
    _In_ PCONTROL_SESSION Session,
    _Inout_ CONTROL_EVENT_PENDING_ENTRY *Entry)
{
    WDFREQUEST request;

    NT_ASSERT(Entry->StopRequest || Entry->DeviceRemoved);
    request = ControlSessionClaimEventLocked(Session,
        Entry->StopRequest ? &Entry->StopRecord : &Entry->RemovedRecord);
    if (request != NULL) {
        if (Entry->StopRequest && Entry->DeviceRemoved) {
            Entry->StopRequest = FALSE;
        } else {
            RtlZeroMemory(Entry, sizeof(*Entry));
        }
    }
    return request;
}

/* A create owns its records until PublishReady or row release. A record
   without a live row is deliverable: it outlives the row by design. */
static WDFREQUEST
ControlSessionMatchPendingLocked(_In_ PCONTROL_SESSION Session)
{
    ULONG index;

    if ((Session->State != ControlSessionActive) || (Session->EventRequest == NULL)) {
        return NULL;
    }
    for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; index++) {
        CONTROL_EVENT_PENDING_ENTRY *entry = &Session->EventPending[index];
        PCONTROL_DISK disk;

        if (!entry->Used) {
            continue;
        }
        disk = ControlSessionFindDiskLocked(Session, entry->DiskId);
        if ((disk == NULL) || ControlDiskIsPublishedLocked(disk)) {
            return ControlSessionMatchEntryLocked(Session, entry);
        }
    }
    return NULL;
}

static
WDFREQUEST
ControlSessionRouteEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record,
    _In_ BOOLEAN CacheOnly,
    _Out_ NTSTATUS *Status)
{
    *Status = STATUS_SUCCESS;
    if (Session->State != ControlSessionActive) {
        return NULL;
    }
    if (!CacheOnly) {
        WDFREQUEST request = ControlSessionClaimEventLocked(Session, Record);
        if (request != NULL) {
            return request;
        }
    }
    if (!ControlSessionCacheEventLocked(Session, Record)) {
        *Status = STATUS_INSUFFICIENT_RESOURCES;
        return ControlSessionBreakLocked(Session);
    }
    return NULL;
}

static
VOID
ControlSessionCompleteEvent(_In_opt_ WDFREQUEST Request, _In_ NTSTATUS Status)
{
    if (Request != NULL) {
        WdfRequestCompleteWithInformation(Request, Status,
            NT_SUCCESS(Status) ? sizeof(YUMEDISK_DISK_EVENT) : 0);
    }
}

/*
 * A row that just went Free may have left a cached lifecycle record (for
 * example the DeviceRemoved of a create that was already responded to). The
 * phase filter no longer skips it once the row is gone, but nothing else would
 * wake a pending application slot, so deliver it here.
 */
VOID
ControlSessionDeliverReleasedPending(
    _In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    WDFREQUEST request;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    request = ControlSessionMatchPendingLocked(Session);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    ControlSessionCompleteEvent(request, STATUS_SUCCESS);
}

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    KIRQL oldIrql;
    WDFREQUEST request;
    NTSTATUS status;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    request = ControlSessionRouteEventLocked(Session, Record, FALSE, &status);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    ControlSessionCompleteEvent(request, status);
}

/* ------------------------------------------------------------------ */
/* Endpoint completion entries                                         */
/* ------------------------------------------------------------------ */

VOID
ControlSessionEventComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    YUMEDISK_DISK_EVENT record;
    WDFREQUEST request;
    NTSTATUS result;
    BOOLEAN cacheOnly;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Disk->Generation != Generation) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return;
    }
    Disk->EventSlotId = 0;
    if (!NT_SUCCESS(Status)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return;
    }

    record = Disk->EventBuffer;
    record.DiskHandle = Disk->Id;
    /* SCSI owns eject attempts. Only Watch confirms a terminal stop. */
    cacheOnly = (Disk->Phase == ControlDiskConfiguring);
    request = ControlSessionRouteEventLocked(Session, &record, cacheOnly, &result);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    ControlSessionCompleteEvent(request, result);
}

NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    KIRQL oldIrql;
    CONTROL_EVENT_PENDING_ENTRY *entry;
    WDFREQUEST request = NULL;
    WDFREQUEST prepare;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive || Disk->Generation != Generation ||
        Disk->Phase != ControlDiskConfiguring || Disk->ChildGone ||
        !Disk->WatchPending || Disk->PrepareDecision != STATUS_PENDING || Disk->PrepareRequest == NULL) {
        NTSTATUS failure = Disk->Generation == Generation && !NT_SUCCESS(Disk->PrepareDecision)
            ? Disk->PrepareDecision : STATUS_DEVICE_NOT_READY;
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return failure;
    }

    /* Commit and transfer completion ownership together. Close cannot
       acknowledge the miniport before this row is routable. */
    prepare = Disk->PrepareRequest;
    Disk->PrepareRequest = NULL;
    Disk->PrepareDecision = STATUS_SUCCESS;
    Disk->Phase = ControlDiskReady;

    /*
     * Only this disk's records are taken here. The pending table is session
     * wide, but a Configuring row belongs to its create transaction; taking
     * another disk's StopRequest at this commit point would deliver it before
     * that unit is exposed. POST_EVENT_SLOT only delivers published rows for the same reason.
     */
    entry = ControlSessionPendingFindLocked(Session, Disk->Id);
    if (entry != NULL) {
        request = ControlSessionMatchEntryLocked(Session, entry);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    ControlSessionCompleteEvent(request, STATUS_SUCCESS);
    WdfRequestComplete(prepare, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

VOID
ControlSessionDropPending(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId)
{
    KIRQL oldIrql;
    CONTROL_EVENT_PENDING_ENTRY *entry;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    entry = ControlSessionPendingFindLocked(Session, DiskId);
    if (entry != NULL) {
        RtlZeroMemory(entry, sizeof(*entry));
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
}

/* ------------------------------------------------------------------ */
/* Event fan-in                                                        */
/* ------------------------------------------------------------------ */

static
VOID
ControlSessionArmOne(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ ULONG64 SlotId)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;
    NTSTATUS status;
    KIRQL oldIrql;

    buffer = ControlMessageAllocate(
        (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_MESSAGE_SIZE);
    if (buffer == NULL) {
        goto disarm;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_MESSAGE_SIZE,
                       YumeDiskCommandSubmitEventSlot,
                       ControlSessionGetId(Session),
                       0,
                       (ULONG)sizeof(YUMEDISK_SUBMIT_EVENT_SLOT));

    slot = &((PYUMEDISK_SUBMIT_EVENT_SLOT)message->Payload)->Slot;
    slot->SessionId = message->Header.SessionId;
    slot->SlotId = SlotId;
    slot->DiskHandle = 0;
    slot->Reserved0 = 0;
    slot->KernelVa = (UINT64)(ULONG_PTR)&Disk->EventBuffer;
    slot->Capacity = (UINT32)sizeof(Disk->EventBuffer);
    slot->Flags = 0;

    status = ControlSlotSubmit(Disk,
                               Generation,
                               NULL,
                               buffer,
                               (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_MESSAGE_SIZE,
                               ControlSlotEvent,
                               0);
    ControlMessageFree(buffer);

    if (NT_SUCCESS(status)) {
        return;
    }

disarm:
    /* An inline completion may already have rearmed this disk. */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation == Generation) && (Disk->EventSlotId == SlotId)) {
        Disk->EventSlotId = 0;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
}

VOID
ControlSessionArmEvents(
    _In_ PCONTROL_SESSION Session)
{
    struct {
        PCONTROL_DISK Disk;
        ULONG64 Generation;
        ULONG64 SlotId;
    } arms[CONTROL_MAX_DISKS];
    ULONG count = 0;
    ULONG index;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Session->State == ControlSessionActive) &&
        (Session->EventRequest != NULL)) {
        for (index = 0; index < CONTROL_MAX_DISKS; index++) {
            PCONTROL_DISK disk = &Session->Disks[index];

            if (((disk->Phase == ControlDiskConfiguring) ||
                 ControlDiskIsPublishedLocked(disk)) &&
                ControlDiskHasEndpointLocked(disk) &&
                (disk->EventSlotId == 0)) {
                do {
                    disk->EventSlotId = ++Session->NextEventSlotId;
                } while (disk->EventSlotId == 0);
                arms[count].Disk = disk;
                arms[count].Generation = disk->Generation;
                arms[count].SlotId = disk->EventSlotId;
                count++;
            }
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    for (index = 0; index < count; index++) {
        ControlSessionArmOne(Session, arms[index].Disk, arms[index].Generation, arms[index].SlotId);
    }
}

VOID
ControlSessionPostEventSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR posted;
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    KIRQL oldIrql;
    NTSTATUS status;
    WDFREQUEST cachedRequest;

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_SUBMIT_EVENT_SLOT)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    posted = &((PYUMEDISK_SUBMIT_EVENT_SLOT)Input->Payload)->Slot;
    if ((posted->SlotId == 0) || (posted->DiskHandle != 0) ||
        (posted->Reserved0 != 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlMessageRetrieveOutputMapping(Request,
                                                 &systemAddress,
                                                 &capacity);
    if (NT_SUCCESS(status) && (capacity < sizeof(YUMEDISK_DISK_EVENT))) {
        status = STATUS_BUFFER_TOO_SMALL;
    }
    if (!NT_SUCCESS(status)) {
        goto reject;
    }

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        status = ControlSessionStateStatus(Session->State);
    } else if (Session->EventRequest != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        status = WdfRequestMarkCancelableEx(Request, ControlSessionCancelEvent);
    }
    if (!NT_SUCCESS(status)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        goto reject;
    }
    Session->EventRequest = Request;
    Session->EventVa = systemAddress;

    /* A pending record is returned before any adapter is armed. Only
       published rows are delivered here; other phases
       are handled by PublishReady or by the release delivery. */
    cachedRequest = ControlSessionMatchPendingLocked(Session);
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    ControlSessionCompleteEvent(cachedRequest, STATUS_SUCCESS);

    ControlSessionArmEvents(Session);

    ControlRuntimeReleaseInFlight(&Session->Runtime);
    return;

reject:
    ControlRuntimeReleaseInFlight(&Session->Runtime);
    WdfRequestComplete(Request, status);
}

VOID
ControlSessionCloseEvents(_In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    WDFREQUEST eventRequest;
    ULONG index;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        Session->Disks[index].EventSlotId = 0;
    }
    eventRequest = ControlSessionClaimEventLocked(Session, NULL);
    RtlZeroMemory(Session->EventPending, sizeof(Session->EventPending));
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (eventRequest != NULL) {
        WdfRequestComplete(eventRequest, STATUS_CANCELLED);
    }
}
