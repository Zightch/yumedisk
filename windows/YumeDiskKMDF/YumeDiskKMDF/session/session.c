/*++
    session/session.c - session lifetime, heartbeat fan-out and the event
    fan-in.

    The session owns the disk table, the disk ids, the single application
    event slot and the close election. It calls miniport commands and PnP
    waits outside its own lock; the only aggregate waits are the per-disk
    unit watch, the child devices going away and the runtime drain.
--*/

#include "../bus/bus.h"
#include "../bus/disk.h"
#include "../control/message.h"
#include "../core/defs.h"
#include "../core/memory.h"
#include "../device/device.h"
#include "../transport/miniport.h"
#include "../transport/runtime.h"
#include "session.h"

static
VOID
ControlEvtWatchdogTimer(
    _In_ WDFTIMER Timer);

static
VOID
ControlEvtCloseWorkItem(
    _In_ WDFWORKITEM WorkItem);

static
VOID
ControlEvtDiskFinalizeWorkItem(
    _In_ WDFWORKITEM WorkItem);

/* ------------------------------------------------------------------ */
/* State helpers                                                       */
/* ------------------------------------------------------------------ */

CONTROL_SESSION_STATE
ControlSessionGetState(
    _In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    CONTROL_SESSION_STATE state;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    state = Session->State;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return state;
}

NTSTATUS
ControlSessionStateStatus(
    _In_ CONTROL_SESSION_STATE State)
{
    switch (State) {
    case ControlSessionActive:
        return STATUS_SUCCESS;
    case ControlSessionInvalid:
    case ControlSessionBroken:
        return STATUS_DEVICE_NOT_READY;
    case ControlSessionClosing:
    case ControlSessionClosed:
    default:
        return STATUS_DELETE_PENDING;
    }
}

ULONGLONG
ControlSessionGetId(
    _In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    ULONGLONG id;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    id = Session->SessionId;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return id;
}

PCONTROL_DISK
ControlSessionFindDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskHandle,
    _Out_opt_ PULONG64 Generation)
{
    KIRQL oldIrql;
    ULONG index;
    PCONTROL_DISK disk = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if ((Session->Disks[index].Phase != ControlDiskFree) &&
            (Session->Disks[index].Id == DiskHandle)) {
            disk = &Session->Disks[index];
            break;
        }
    }
    if ((disk != NULL) && (Generation != NULL)) {
        /* Snapshot the identity in the same critical section that found the
           row; callers compare this value instead of re-reading the field. */
        *Generation = disk->Generation;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return disk;
}

NTSTATUS
ControlSessionBeginOp(
    _In_ PCONTROL_SESSION Session)
{
    CONTROL_SESSION_STATE state;

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        return ControlSessionStateStatus(state);
    }

    InterlockedIncrement(&Session->ControlOps);

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        ControlSessionEndOp(Session);
        return ControlSessionStateStatus(state);
    }

    return STATUS_SUCCESS;
}

/*
 * A teardown transaction may still run after the session went Broken: Broken
 * only stops new application commands. An external child removal must finish
 * there, otherwise close has to finish it and the row stays live until then.
 * Closing/Closed still reject: close owns the remaining rows.
 */
NTSTATUS
ControlSessionBeginTeardownOp(
    _In_ PCONTROL_SESSION Session)
{
    CONTROL_SESSION_STATE state;

    state = ControlSessionGetState(Session);
    if ((state != ControlSessionActive) &&
        (state != ControlSessionBroken)) {
        return ControlSessionStateStatus(state);
    }

    InterlockedIncrement(&Session->ControlOps);

    state = ControlSessionGetState(Session);
    if ((state != ControlSessionActive) &&
        (state != ControlSessionBroken)) {
        ControlSessionEndOp(Session);
        return ControlSessionStateStatus(state);
    }

    return STATUS_SUCCESS;
}

VOID
ControlSessionEndOp(
    _In_ PCONTROL_SESSION Session)
{
    if (InterlockedDecrement(&Session->ControlOps) == 0) {
        KeSetEvent(&Session->ControlOpsDoneEvent,
                   IO_NO_INCREMENT,
                   FALSE);
    }
}

VOID
ControlSessionWaitOps(
    _In_ PCONTROL_SESSION Session)
{
    for (;;) {
        if (InterlockedCompareExchange(&Session->ControlOps, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Session->ControlOpsDoneEvent);
        if (InterlockedCompareExchange(&Session->ControlOps, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Session->ControlOpsDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

static
ULONGLONG
ControlSessionGenerateId(
    VOID)
{
    ULONGLONG id;

    id = (ULONGLONG)KeQueryInterruptTime();
    id ^= ((ULONGLONG)(ULONG_PTR)PsGetCurrentProcessId()) << 32;
    id ^= (ULONGLONG)(ULONG_PTR)PsGetCurrentThreadId();

    return (id == 0) ? 1 : id;
}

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

/* Caller holds Session->Lock. Finds the live row for a disk id; NULL when the
   row was already released (a cached lifecycle record may outlive it). */
static
PCONTROL_DISK
ControlSessionFindDiskLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId)
{
    ULONG index;

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase != ControlDiskFree) && (disk->Id == DiskId)) {
            return disk;
        }
    }

    return NULL;
}

/* Caller holds Session->Lock. StopRequest goes before DeviceRemoved for the
   same disk because it blocks an eject attempt; the entry is released only
   after both bits are cleared. */
static
BOOLEAN
ControlSessionTakeEntryLocked(
    _Inout_ CONTROL_EVENT_PENDING_ENTRY *Entry,
    _Out_ YUMEDISK_DISK_EVENT *Record)
{
    if (Entry->StopRequest) {
        *Record = Entry->StopRecord;
        Entry->StopRequest = FALSE;
    } else if (Entry->DeviceRemoved) {
        *Record = Entry->RemovedRecord;
        Entry->DeviceRemoved = FALSE;
    } else {
        return FALSE;
    }

    if (!Entry->StopRequest && !Entry->DeviceRemoved) {
        RtlZeroMemory(Entry, sizeof(*Entry));
    }
    return TRUE;
}

/* PublishReady: only this disk's records. A Configuring row is the create
   transaction's; taking another disk's record here would deliver a StopRequest
   for a unit that is not exposed yet. */
static
BOOLEAN
ControlSessionTakePendingForDiskLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId,
    _Out_ YUMEDISK_DISK_EVENT *Record)
{
    CONTROL_EVENT_PENDING_ENTRY *entry;

    entry = ControlSessionPendingFindLocked(Session, DiskId);
    return (entry != NULL) &&
           ControlSessionTakeEntryLocked(entry, Record);
}

/* POST_EVENT_SLOT: only rows the application can act on. Starting/Configuring
   rows belong to their create transaction: a published row's records are
   delivered by PublishReady, and a row that fails after the response is
   released and its records are delivered by the release delivery. Rows without
   a live row (already released) are deliverable: the record outlives the row
   by design. */
static
BOOLEAN
ControlSessionTakeDeliverablePendingLocked(
    _In_ PCONTROL_SESSION Session,
    _Out_ YUMEDISK_DISK_EVENT *Record)
{
    ULONG index;

    for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; index++) {
        CONTROL_EVENT_PENDING_ENTRY *entry = &Session->EventPending[index];
        PCONTROL_DISK disk;

        if (!entry->Used) {
            continue;
        }

        disk = ControlSessionFindDiskLocked(Session, entry->DiskId);
        if (disk != NULL) {
            BOOLEAN deliverable;

            deliverable = (disk->Phase == ControlDiskReady) ||
                          (disk->Phase == ControlDiskEjectPending) ||
                          ((disk->Phase == ControlDiskStopping) &&
                           (disk->StopKind == ControlStopEject));
            if (!deliverable) {
                continue;
            }
        }

        if (ControlSessionTakeEntryLocked(entry, Record)) {
            return TRUE;
        }
    }

    return FALSE;
}

/* Caller holds Session->Lock and takes the pending request out. The session
   stops admitting commands; the caller completes the request with a definite
   error after releasing the lock. */
static
WDFREQUEST
ControlSessionBreakLocked(
    _In_ PCONTROL_SESSION Session)
{
    WDFREQUEST request = NULL;

    if (Session->State == ControlSessionActive) {
        Session->State = ControlSessionBroken;
    }

    if (Session->EventRequest != NULL) {
        request = Session->EventRequest;
        Session->EventRequest = NULL;
        Session->EventVa = NULL;
        Session->EventCapacity = 0;
    }

    return request;
}

/* Caller holds Session->Lock and has checked EventRequest/EventVa. */
static
WDFREQUEST
ControlSessionTakeEventRequestLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    WDFREQUEST request;

    if ((Session->EventRequest == NULL) || (Session->EventVa == NULL) ||
        (Session->EventCapacity < sizeof(YUMEDISK_DISK_EVENT))) {
        return NULL;
    }

    RtlCopyMemory(Session->EventVa, Record, sizeof(YUMEDISK_DISK_EVENT));

    request = Session->EventRequest;
    Session->EventRequest = NULL;
    Session->EventVa = NULL;
    Session->EventCapacity = 0;
    return request;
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
    YUMEDISK_DISK_EVENT record;
    WDFREQUEST request = NULL;
    WDFREQUEST failed = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Session->State == ControlSessionActive) &&
        (Session->EventRequest != NULL) &&
        ControlSessionTakeDeliverablePendingLocked(Session, &record)) {
        request = ControlSessionTakeEventRequestLocked(Session, &record);
        if ((request == NULL) &&
            !ControlSessionCacheEventLocked(Session, &record)) {
            failed = ControlSessionBreakLocked(Session);
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
    if (failed != NULL) {
        WdfRequestComplete(failed, STATUS_INSUFFICIENT_RESOURCES);
    }
}

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    KIRQL oldIrql;
    WDFREQUEST request = NULL;
    WDFREQUEST failed = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State == ControlSessionActive) {
        request = ControlSessionTakeEventRequestLocked(Session, Record);
        if ((request == NULL) &&
            !ControlSessionCacheEventLocked(Session, Record)) {
            failed = ControlSessionBreakLocked(Session);
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
    if (failed != NULL) {
        WdfRequestComplete(failed, STATUS_INSUFFICIENT_RESOURCES);
    }
}

VOID
ControlSessionNoteStopRequest(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    UNREFERENCED_PARAMETER(Session);

    if (Disk->Phase == ControlDiskReady) {
        Disk->Phase = ControlDiskStopping;
        Disk->StopKind = ControlStopEject;
        Disk->EjectAttempt = Record->Flags;
        return;
    }

    if ((Disk->Phase == ControlDiskStopping) ||
        (Disk->Phase == ControlDiskEjectPending)) {
        if (Disk->StopKind != ControlStopEject) {
            return;
        }
        /*
         * A new attempt number means the previous attempt ran out of budget
         * and the unit is draining again. The node stays removable by
         * RemoveDisk either way, and the app must see this new attempt.
         */
        if (Record->Flags != Disk->EjectAttempt) {
            Disk->Phase = ControlDiskEjectPending;
        }
        Disk->EjectAttempt = Record->Flags;
    }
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
    BOOLEAN haveRecord = FALSE;
    BOOLEAN cacheOnly = FALSE;
    YUMEDISK_DISK_EVENT record;
    WDFREQUEST request = NULL;
    WDFREQUEST failed = NULL;

    RtlZeroMemory(&record, sizeof(record));

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Disk->Generation == Generation) {
        Disk->EventArmed = FALSE;

        if (NT_SUCCESS(Status) && (Disk->EventBuffer != NULL)) {
            RtlCopyMemory(&record,
                          Disk->EventBuffer,
                          sizeof(YUMEDISK_DISK_EVENT));
            /* The miniport writes the adapter-local target id. */
            record.DiskHandle = Disk->Id;
            haveRecord = TRUE;

            /*
             * The row is not visible yet: keep the record (with its attempt
             * number) and apply it at the create commit point. No state
             * transition and no delivery before Ready.
             */
            if (Disk->Phase == ControlDiskConfiguring) {
                cacheOnly = TRUE;
            } else if (record.EventKind ==
                       (UINT32)YumeDiskDiskEventStopRequest) {
                ControlSessionNoteStopRequest(Session, Disk, &record);
            }
        }

        if (haveRecord && (Session->State == ControlSessionActive)) {
            if (cacheOnly) {
                if (!ControlSessionCacheEventLocked(Session, &record)) {
                    failed = ControlSessionBreakLocked(Session);
                }
            } else {
                request = ControlSessionTakeEventRequestLocked(Session,
                                                               &record);
                if ((request == NULL) &&
                    !ControlSessionCacheEventLocked(Session, &record)) {
                    failed = ControlSessionBreakLocked(Session);
                }
            }
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
    if (failed != NULL) {
        WdfRequestComplete(failed, STATUS_INSUFFICIENT_RESOURCES);
    }
}

NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    KIRQL oldIrql;
    CONTROL_EVENT_PENDING_ENTRY *entry;
    YUMEDISK_DISK_EVENT record;
    WDFREQUEST request = NULL;
    WDFREQUEST failed = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Disk->Generation != Generation) ||
        (Disk->Phase != ControlDiskConfiguring) ||
        Disk->ChildGone ||
        !Disk->PrepareDecided ||
        !NT_SUCCESS(Disk->PrepareDecision)) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }

    Disk->Phase = ControlDiskReady;

    /*
     * Only this disk's records are taken here. The pending table is session
     * wide, but a Configuring row belongs to its create transaction; taking
     * another disk's StopRequest at this commit point would deliver it before
     * that unit is exposed. POST_EVENT_SLOT only delivers Ready/EjectPending/
     * Stopping(Eject) rows for the same reason.
     */
    entry = ControlSessionPendingFindLocked(Session, Disk->Id);
    if (entry != NULL) {
        if (entry->StopRequest) {
            /* Apply the attempt before the application sees the record. */
            ControlSessionNoteStopRequest(Session, Disk, &entry->StopRecord);
        }

        if ((Session->State == ControlSessionActive) &&
            ControlSessionTakePendingForDiskLocked(Session,
                                                   Disk->Id,
                                                   &record)) {
            request = ControlSessionTakeEventRequestLocked(Session, &record);
            if ((request == NULL) &&
                !ControlSessionCacheEventLocked(Session, &record)) {
                failed = ControlSessionBreakLocked(Session);
            }
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
    if (failed != NULL) {
        WdfRequestComplete(failed, STATUS_INSUFFICIENT_RESOURCES);
    }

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

VOID
ControlSessionWatchComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    BOOLEAN finalize = FALSE;
    BOOLEAN applied = FALSE;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Disk->Generation == Generation) {
        Disk->WatchPending = FALSE;
        Disk->WatchStatus = Status;
        applied = TRUE;

        if (NT_SUCCESS(Status) &&
            (Disk->StopKind == ControlStopEject) &&
            ((Disk->Phase == ControlDiskStopping) ||
             (Disk->Phase == ControlDiskEjectPending)) &&
            (Session->State != ControlSessionClosed)) {
            finalize = TRUE;
        } else if (!NT_SUCCESS(Status) &&
                   (Disk->Phase == ControlDiskReady) &&
                   (Disk->StopKind == ControlStopNone) &&
                   (Session->State != ControlSessionClosed)) {
            /*
             * The unit stopped without any removal command from this driver:
             * a PnP remove/disable of the child adapter completed the armed
             * UnitWatch with an error. That is the external removal.
             */
            Disk->Phase = ControlDiskRemoving;
            Disk->StopKind = ControlStopExternal;
            finalize = TRUE;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!applied) {
        /* A late completion from a released row must not wake a reused one. */
        return;
    }

    KeSetEvent(&Disk->WatchEvent, IO_NO_INCREMENT, FALSE);

    if (finalize && (Disk->FinalizeWorkItem != NULL)) {
        ControlGetDiskWorkContext(Disk->FinalizeWorkItem)->Generation =
            Generation;
        WdfWorkItemEnqueue(Disk->FinalizeWorkItem);
    }
}

/* ------------------------------------------------------------------ */
/* Event fan-in                                                        */
/* ------------------------------------------------------------------ */

static
VOID
ControlSessionArmOne(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 SlotId)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;
    NTSTATUS status;
    KIRQL oldIrql;

    buffer = ControlMessageAllocate(88);
    if (buffer == NULL) {
        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        if ((Disk->EventSlotId == SlotId) && Disk->EventArmed) {
            Disk->EventArmed = FALSE;
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       88,
                       YumeDiskCommandSubmitEventSlot,
                       ControlSessionGetId(Session),
                       0,
                       (ULONG)sizeof(YUMEDISK_SUBMIT_EVENT_SLOT));

    slot = &((PYUMEDISK_SUBMIT_EVENT_SLOT)message->Payload)->Slot;
    slot->SessionId = message->Header.SessionId;
    slot->SlotId = SlotId;
    slot->DiskHandle = 0;
    slot->Reserved0 = 0;
    slot->KernelVa = (UINT64)(ULONG_PTR)Disk->EventBuffer;
    slot->Capacity = (UINT32)sizeof(YUMEDISK_DISK_EVENT);
    slot->Flags = 0;

    status = ControlSlotSubmit(Session,
                               Disk,
                               NULL,
                               buffer,
                               88,
                               ControlSlotEvent,
                               0);
    ControlMessageFree(buffer);

    if (!NT_SUCCESS(status)) {
        /*
         * The submission never reached the miniport; undo the arming so the
         * next event slot submission tries this disk again. An inline
         * completion has already cleared the flag and does not match.
         */
        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        if ((Disk->EventSlotId == SlotId) && Disk->EventArmed) {
            Disk->EventArmed = FALSE;
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);
    }
}

VOID
ControlSessionArmEvents(
    _In_ PCONTROL_SESSION Session)
{
    PCONTROL_DISK disks[CONTROL_MAX_DISKS];
    ULONG64 slotIds[CONTROL_MAX_DISKS];
    ULONG count = 0;
    ULONG index;
    BOOLEAN armed = FALSE;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Session->State == ControlSessionActive) &&
        (Session->EventRequest != NULL)) {
        for (index = 0; index < CONTROL_MAX_DISKS; index++) {
            PCONTROL_DISK disk = &Session->Disks[index];

            if (((disk->Phase == ControlDiskConfiguring) ||
                 (disk->Phase == ControlDiskReady) ||
                 ((disk->Phase == ControlDiskStopping) &&
                  (disk->StopKind == ControlStopEject)) ||
                 (disk->Phase == ControlDiskEjectPending)) &&
                disk->EndpointAttached &&
                !disk->EventArmed &&
                (disk->EventBuffer != NULL)) {
                disk->EventArmed = TRUE;
                disk->EventSlotId = ++Session->NextEventSlotId;
                disks[count] = disk;
                slotIds[count] = disk->EventSlotId;
                count++;
                armed = TRUE;
            }
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!armed) {
        return;
    }

    for (index = 0; index < count; index++) {
        ControlSessionArmOne(Session, disks[index], slotIds[index]);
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
    WDFREQUEST cachedRequest = NULL;
    YUMEDISK_DISK_EVENT record;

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

    if (ControlSessionGetState(Session) != ControlSessionActive) {
        WdfRequestComplete(
            Request,
            ControlSessionStateStatus(ControlSessionGetState(Session)));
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
    if (!NT_SUCCESS(status)) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        WdfRequestComplete(Request, status);
        return;
    }
    if (capacity < sizeof(YUMEDISK_DISK_EVENT)) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        WdfRequestComplete(
            Request,
            ControlSessionStateStatus(ControlSessionClosing));
        return;
    }
    if (Session->EventRequest != NULL) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return;
    }
    Session->EventRequest = Request;
    Session->EventVa = systemAddress;
    Session->EventCapacity = capacity;

    /* A pending record is returned before any adapter is armed. Only
       Ready/EjectPending/Stopping(Eject) rows are delivered here; other phases
       are handled by PublishReady or by the release delivery. */
    if (ControlSessionTakeDeliverablePendingLocked(Session, &record)) {
        cachedRequest = ControlSessionTakeEventRequestLocked(Session, &record);
        if (cachedRequest == NULL) {
            (void)ControlSessionCacheEventLocked(Session, &record);
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (cachedRequest != NULL) {
        WdfRequestCompleteWithInformation(
            cachedRequest,
            STATUS_SUCCESS,
            (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }

    ControlSessionArmEvents(Session);

    ControlRuntimeReleaseInFlight(&Session->Runtime);
}

/* ------------------------------------------------------------------ */
/* Heartbeat                                                           */
/* ------------------------------------------------------------------ */

VOID
ControlSessionHeartbeat(
    _In_ PCONTROL_SESSION Session)
{
    InterlockedExchange64(&Session->LastHeartbeat,
                          (LONG64)KeQueryInterruptTime());

    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
        WdfTimerStart(Session->WatchdogTimer,
                      WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));
    }
}

/* ------------------------------------------------------------------ */
/* Open                                                                */
/* ------------------------------------------------------------------ */

NTSTATUS
ControlSessionOpen(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject)
{
    PCONTROL_DEVICE deviceContext;
    WDF_TIMER_CONFIG timerConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    KIRQL oldIrql;
    ULONG index;
    NTSTATUS status;

    deviceContext = ControlGetDeviceContext(Device);

    KeInitializeSpinLock(&Session->Lock);
    KeInitializeEvent(&Session->CloseDoneEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->PollDoneEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Session->ControlOpsDoneEvent,
                      NotificationEvent,
                      FALSE);

    Session->State = ControlSessionInvalid;
    Session->SessionId = 0;
    Session->Device = Device;
    Session->FileObject = FileObject;
    Session->LastHeartbeat = (LONG64)KeQueryInterruptTime();
    Session->WatchdogTimer = NULL;
    Session->CloseWorkItem = NULL;

    Session->EventRequest = NULL;
    Session->EventVa = NULL;
    Session->EventCapacity = 0;
    Session->NextEventSlotId = 0;
    Session->NextGeneration = 0;
    Session->PollRefs = 0;
    Session->ControlOps = 0;
    Session->CloseFailure = STATUS_SUCCESS;

    RtlZeroMemory(Session->EventPending, sizeof(Session->EventPending));
    RtlZeroMemory(Session->Disks, sizeof(Session->Disks));

    status = ControlRuntimeInitialize(&Session->Runtime);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        PCONTROL_DISK_WORK workContext;

        disk->Session = Session;
        disk->Phase = ControlDiskFree;
        disk->StopKind = ControlStopNone;

        KeInitializeEvent(&disk->ChildGoneEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->StartEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->WatchEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->SubmitDoneEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->SyncDoneEvent, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->PrepareArriveEvent,
                          NotificationEvent,
                          FALSE);

        disk->EventBuffer = (PUCHAR)ControlAllocate(
            sizeof(YUMEDISK_DISK_EVENT),
            CONTROL_TAG_MESSAGE);
        if (disk->EventBuffer == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        WDF_WORKITEM_CONFIG_INIT(&workItemConfig,
                                 ControlEvtDiskFinalizeWorkItem);
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_DISK_WORK);
        attributes.ParentObject = FileObject;
        status = WdfWorkItemCreate(&workItemConfig,
                                   &attributes,
                                   &disk->FinalizeWorkItem);
        if (!NT_SUCCESS(status)) {
            break;
        }

        workContext = ControlGetDiskWorkContext(disk->FinalizeWorkItem);
        workContext->Disk = disk;
    }

    if (NT_SUCCESS(status)) {
        WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig,
                                       ControlEvtWatchdogTimer,
                                       CONTROL_WATCHDOG_PERIOD_MS);
        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = FileObject;
        status = WdfTimerCreate(&timerConfig,
                                &attributes,
                                &Session->WatchdogTimer);
    }

    if (NT_SUCCESS(status)) {
        WDF_WORKITEM_CONFIG_INIT(&workItemConfig, ControlEvtCloseWorkItem);
        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = FileObject;
        status = WdfWorkItemCreate(&workItemConfig,
                                   &attributes,
                                   &Session->CloseWorkItem);
    }

    if (!NT_SUCCESS(status)) {
        for (index = 0; index < CONTROL_MAX_DISKS; index++) {
            if (Session->Disks[index].EventBuffer != NULL) {
                ControlFree(Session->Disks[index].EventBuffer);
                Session->Disks[index].EventBuffer = NULL;
            }
        }
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    Session->SessionId = ControlSessionGenerateId();

    KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
    deviceContext->Session = Session;
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);

    WdfTimerStart(Session->WatchdogTimer,
                  WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->State = ControlSessionActive;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Close                                                               */
/* ------------------------------------------------------------------ */

static
BOOLEAN
ControlSessionElectClose(
    _In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    BOOLEAN elected = FALSE;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if ((Session->State == ControlSessionActive) ||
        (Session->State == ControlSessionBroken)) {
        Session->State = ControlSessionClosing;
        elected = TRUE;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return elected;
}

static
VOID
ControlSessionWaitPollRefs(
    _In_ PCONTROL_SESSION Session)
{
    for (;;) {
        if (InterlockedCompareExchange(&Session->PollRefs, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Session->PollDoneEvent);
        if (InterlockedCompareExchange(&Session->PollRefs, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Session->PollDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

VOID
ControlSessionClose(
    _In_ PCONTROL_SESSION Session)
{
    PCONTROL_DEVICE device;
    WDFREQUEST eventRequest = NULL;
    BOOLEAN wake[CONTROL_MAX_DISKS];
    KIRQL oldIrql;
    ULONG index;
    NTSTATUS failure = STATUS_SUCCESS;

    if (!ControlSessionElectClose(Session)) {
        if (ControlSessionGetState(Session) == ControlSessionClosing) {
            KeWaitForSingleObject(&Session->CloseDoneEvent,
                                  Executive,
                                  KernelMode,
                                  FALSE,
                                  NULL);
        }
        return;
    }

    device = ControlGetDeviceContext(Session->Device);

    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
    }

    /*
     * 1. A create blocked on its child start is released here. Close owns the
     *    row from now on; the create transaction sees the failed start and
     *    rolls back. No deadline: the child terminal state is still delivered
     *    by the child's own report or cleanup callback.
     */
    RtlZeroMemory(wake, sizeof(wake));
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase == ControlDiskStarting) ||
            (disk->Phase == ControlDiskConfiguring)) {
            if (!disk->StartSettled) {
                disk->StartSettled = TRUE;
                disk->StartStatus = STATUS_DEVICE_NOT_READY;
            }
            wake[index] = TRUE;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (wake[index]) {
            KeSetEvent(&Session->Disks[index].StartEvent,
                       IO_NO_INCREMENT,
                       FALSE);
        }
    }

    /*
     * 1b. Complete every pending PrepareReady as CANCELLED before the create
     *     transactions finish. A create that already recorded success keeps
     *     it; a later conflicting decision makes it fail instead of
     *     publishing, and close waits for that transaction below.
     */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        ULONG64 generation;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        generation = disk->Generation;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (generation != 0) {
            ControlDiskCancelPrepare(disk, generation, STATUS_CANCELLED);
        }
    }

    /*
     * 2. Every control transaction has finished: creates rolled back and
     *    removes/eject finalizers released their rows.
     */
    ControlSessionWaitOps(Session);

    /*
     * 3. Sweep the rows this close owns. A leftover Starting/Configuring row
     *    means its transaction died without releasing it; the force flag lets
     *    the sweep finish it. Every row waits for its own child.
     */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        ULONG64 generation;
        CONTROL_DISK_PHASE phase;
        NTSTATUS status;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        phase = disk->Phase;
        generation = disk->Generation;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (phase == ControlDiskFree) {
            continue;
        }

        status = ControlDiskColdRemove(disk, generation, TRUE, TRUE);
        if (NT_SUCCESS(failure) && !NT_SUCCESS(status) &&
            (status != STATUS_DEVICE_BUSY) &&
            (status != STATUS_NOT_FOUND)) {
            failure = status;
        }
    }

    /* 4. From here the observer work item can no longer reach this session. */
    KeAcquireSpinLock(&device->Lock, &oldIrql);
    device->Session = NULL;
    KeReleaseSpinLock(&device->Lock, oldIrql);

    ControlSessionWaitPollRefs(Session);

    /* 5. Withdraw internal event submissions and complete the application
       event slot as cancelled. Pending records die with the session. */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        Session->Disks[index].EventArmed = FALSE;
    }
    eventRequest = Session->EventRequest;
    Session->EventRequest = NULL;
    Session->EventVa = NULL;
    Session->EventCapacity = 0;
    RtlZeroMemory(Session->EventPending, sizeof(Session->EventPending));
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (eventRequest != NULL) {
        WdfRequestComplete(eventRequest, STATUS_CANCELLED);
    }

    /*
     * 6. Every unit is stopped and every endpoint detached, so the miniport
     *    will not write a slot buffer again. Revoke the slot owners still on
     *    the active table with STATUS_CANCELLED. A normal application cancel
     *    already released its batch; a killed application never got the
     *    chance. Both paths end in this same completion.
     */
    ControlRuntimeRevokeSlots(Session);

    /*
     * 7. Both counters must now be zero through the driver's own completions.
     *    The wait stays as the barrier that exposes a missed owner as a hard
     *    hang instead of a silently leaked request.
     */
    ControlRuntimeWaitDrained(&Session->Runtime);

    ControlRuntimeTeardown(&Session->Runtime);

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (Session->Disks[index].EventBuffer != NULL) {
            ControlFree(Session->Disks[index].EventBuffer);
            Session->Disks[index].EventBuffer = NULL;
        }
    }

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->CloseFailure = failure;
    Session->State = ControlSessionClosed;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    KeSetEvent(&Session->CloseDoneEvent, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* RemoveAllDisks                                                     */
/* ------------------------------------------------------------------ */

static
VOID
ControlSessionCompleteRemoveAll(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ NTSTATUS Status)
{
    PVOID output = NULL;
    size_t outputLength = 0;

    if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
            Request,
            (size_t)YUMEDISK_MESSAGE_BASE_SIZE,
            &output,
            &outputLength)) &&
        (outputLength >= (size_t)YUMEDISK_MESSAGE_BASE_SIZE)) {
        PYUMEDISK_MESSAGE response = (PYUMEDISK_MESSAGE)output;

        RtlZeroMemory(response, YUMEDISK_MESSAGE_BASE_SIZE);
        response->Header.Size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
        response->Header.Command = YumeDiskCommandRemoveAllDisks;
        response->Header.Status = Status;
        response->Header.SessionId = ControlSessionGetId(Session);
        response->Header.TxId = Input->Header.TxId;
        response->Header.Flags = Input->Header.Flags;

        WdfRequestCompleteWithInformation(Request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)YUMEDISK_MESSAGE_BASE_SIZE);
        return;
    }

    WdfRequestComplete(Request,
                       NT_SUCCESS(Status) ? STATUS_SUCCESS : Status);
}

VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    typedef struct _CONTROL_REMOVE_CLAIM {
        PCONTROL_DISK Disk;
        ULONG64 Generation;
    } CONTROL_REMOVE_CLAIM;

    CONTROL_REMOVE_CLAIM claims[CONTROL_MAX_DISKS];
    ULONG claimCount = 0;
    NTSTATUS failure = STATUS_SUCCESS;
    NTSTATUS status;
    ULONG index;
    KIRQL oldIrql;

    if ((Input->Header.PayloadLength != 0) ||
        ((Input->Header.Flags & ~YUMEDISK_SESSION_CLOSE_FLAG) != 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    /*
     * The CLOSE flag runs the one close election, not a second removal path.
     * It also completes a pending application event slot as CANCELLED, so the
     * application can join its event thread immediately after this call.
     */
    if ((Input->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0) {
        ControlSessionClose(Session);

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        failure = Session->CloseFailure;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        ControlSessionCompleteRemoveAll(Session, Request, Input, failure);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    /*
     * Snapshot the rows this call owns. A row another transaction already
     * holds is left to that transaction; a row created after this snapshot
     * belongs to its create transaction or to close.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        BOOLEAN removable;

        removable = (disk->Phase == ControlDiskReady) ||
                    (disk->Phase == ControlDiskEjectPending) ||
                    ((disk->Phase == ControlDiskStopping) &&
                     (disk->StopKind == ControlStopEject));
        if (removable && (disk->Generation != 0) &&
            (claimCount < CONTROL_MAX_DISKS)) {
            claims[claimCount].Disk = disk;
            claims[claimCount].Generation = disk->Generation;
            claimCount++;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    for (index = 0; index < claimCount; index++) {
        status = ControlDiskColdRemove(claims[index].Disk,
                                       claims[index].Generation,
                                       TRUE,
                                       FALSE);
        /* BUSY/NOT_FOUND means another transaction took the row; it owns the
           rest of that removal. */
        if (NT_SUCCESS(failure) && !NT_SUCCESS(status) &&
            (status != STATUS_DEVICE_BUSY) &&
            (status != STATUS_NOT_FOUND)) {
            failure = status;
        }
    }

    ControlSessionEndOp(Session);

    ControlSessionCompleteRemoveAll(Session, Request, Input, failure);
}

/* ------------------------------------------------------------------ */
/* Callbacks                                                           */
/* ------------------------------------------------------------------ */

static
VOID
ControlEvtWatchdogTimer(
    _In_ WDFTIMER Timer)
{
    PCONTROL_SESSION session;
    ULONGLONG now;
    ULONGLONG last;

    session = ControlGetSessionContext(WdfTimerGetParentObject(Timer));
    if (session == NULL) {
        return;
    }

    if (ControlSessionGetState(session) != ControlSessionActive) {
        return;
    }

    last = (ULONGLONG)InterlockedCompareExchange64(&session->LastHeartbeat,
                                                   0,
                                                   0);
    now = KeQueryInterruptTime();
    if ((now >= last) && ((now - last) >= CONTROL_HEARTBEAT_TIMEOUT_100NS)) {
        WdfWorkItemEnqueue(session->CloseWorkItem);
    }
}

static
VOID
ControlEvtCloseWorkItem(
    _In_ WDFWORKITEM WorkItem)
{
    PCONTROL_SESSION session;

    session = ControlGetSessionContext(WdfWorkItemGetParentObject(WorkItem));
    if (session == NULL) {
        return;
    }

    ControlSessionClose(session);
}

static
VOID
ControlEvtDiskFinalizeWorkItem(
    _In_ WDFWORKITEM WorkItem)
{
    PCONTROL_DISK_WORK context;

    context = ControlGetDiskWorkContext(WorkItem);
    if ((context == NULL) || (context->Disk == NULL)) {
        return;
    }

    ControlDiskFinalizeEject(context->Disk, context->Generation);
}
