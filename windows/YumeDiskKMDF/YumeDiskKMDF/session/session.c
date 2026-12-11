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
    _In_ ULONG DiskHandle)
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
/* Event cache and delivery                                            */
/* ------------------------------------------------------------------ */

/* Caller holds Session->Lock. */
static
VOID
ControlSessionCacheEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    ULONG index;
    ULONG freeIndex = CONTROL_EVENT_CACHE_SIZE;

    for (index = 0; index < CONTROL_EVENT_CACHE_SIZE; index++) {
        if (Session->EventCache[index].Used) {
            if ((Session->EventCache[index].Record.DiskHandle ==
                 Record->DiskHandle) &&
                (Session->EventCache[index].Record.EventKind ==
                 Record->EventKind)) {
                /*
                 * One TargetRemoved per disk; a StopPending is replaced when
                 * it belongs to a newer eject attempt, because the app must
                 * ack the attempt number the driver is waiting for.
                 */
                if ((Record->EventKind ==
                     (UINT32)YumeDiskDiskEventStopPending) &&
                    (Session->EventCache[index].Record.Flags !=
                     Record->Flags)) {
                    Session->EventCache[index].Record = *Record;
                }
                return;
            }
        } else if (freeIndex == CONTROL_EVENT_CACHE_SIZE) {
            freeIndex = index;
        }
    }

    if (freeIndex == CONTROL_EVENT_CACHE_SIZE) {
        return;
    }

    Session->EventCache[freeIndex].Used = TRUE;
    Session->EventCache[freeIndex].Record = *Record;
}

VOID
ControlSessionCacheEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    ControlSessionCacheEventLocked(Session, Record);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
}

/* Caller holds Session->Lock. */
static
BOOLEAN
ControlSessionTakeCachedLocked(
    _In_ PCONTROL_SESSION Session,
    _Out_ YUMEDISK_DISK_EVENT *Record)
{
    ULONG index;

    for (index = 0; index < CONTROL_EVENT_CACHE_SIZE; index++) {
        if (Session->EventCache[index].Used) {
            *Record = Session->EventCache[index].Record;
            Session->EventCache[index].Used = FALSE;
            return TRUE;
        }
    }

    return FALSE;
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

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    KIRQL oldIrql;
    WDFREQUEST request = NULL;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State == ControlSessionActive) {
        request = ControlSessionTakeEventRequestLocked(Session, Record);
        if (request == NULL) {
            ControlSessionCacheEventLocked(Session, Record);
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
}

VOID
ControlSessionNoteStopPending(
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
    YUMEDISK_DISK_EVENT record;
    WDFREQUEST request = NULL;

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

            if (record.EventKind ==
                (UINT32)YumeDiskDiskEventStopPending) {
                ControlSessionNoteStopPending(Session, Disk, &record);
            }
        }

        if (haveRecord && (Session->State == ControlSessionActive)) {
            request = ControlSessionTakeEventRequestLocked(Session, &record);
            if (request == NULL) {
                ControlSessionCacheEventLocked(Session, &record);
            }
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (request != NULL) {
        WdfRequestCompleteWithInformation(request,
                                          STATUS_SUCCESS,
                                          (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));
    }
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
            Disk->Broken = TRUE;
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

            if (((disk->Phase == ControlDiskReady) ||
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
    Session->EventSlotId = posted->SlotId;

    /* A cached record is returned before any adapter is armed. */
    if (ControlSessionTakeCachedLocked(Session, &record)) {
        cachedRequest = ControlSessionTakeEventRequestLocked(Session, &record);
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
    PCONTROL_DISK disks[CONTROL_MAX_DISKS];
    ULONG count = 0;
    ULONG failures = 0;
    ULONG index;
    KIRQL oldIrql;

    InterlockedExchange64(&Session->LastHeartbeat,
                          (LONG64)KeQueryInterruptTime());

    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
        WdfTimerStart(Session->WatchdogTimer,
                      WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));
    }

    /*
     * Take one synchronous reference per adapter before the fan-out; a
     * removal that starts now waits for it before it clears the adapter.
     */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];

        if ((disk->Phase == ControlDiskReady) &&
            disk->EndpointAttached &&
            (disk->MiniportDeviceObject != NULL)) {
            InterlockedIncrement(&disk->SyncRefs);
            disks[count] = disk;
            count++;
        }
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    for (index = 0; index < count; index++) {
        PVOID buffer;
        PYUMEDISK_MESSAGE message;
        NTSTATUS status;

        buffer = ControlMessageAllocate((ULONG)YUMEDISK_MESSAGE_BASE_SIZE);
        if (buffer == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            message = ControlMessageAt(buffer);
            ControlMessageInit(message,
                               (ULONG)YUMEDISK_MESSAGE_BASE_SIZE,
                               YumeDiskCommandHeartbeat,
                               ControlSessionGetId(Session),
                               0,
                               0);

            status = ControlMiniportCall(disks[index],
                                         buffer,
                                         (ULONG)YUMEDISK_MESSAGE_BASE_SIZE);
            ControlMessageFree(buffer);
        }

        if (!NT_SUCCESS(status)) {
            failures++;
            KeAcquireSpinLock(&Session->Lock, &oldIrql);
            disks[index]->Broken = TRUE;
            KeReleaseSpinLock(&Session->Lock, oldIrql);
        }

        if (InterlockedDecrement(&disks[index]->SyncRefs) == 0) {
            KeSetEvent(&disks[index]->SyncDoneEvent,
                       IO_NO_INCREMENT,
                       FALSE);
        }
    }

    /* One failed adapter only marks that disk broken; the session ends only
       when every adapter failed. */
    if ((count > 0) && (failures == count)) {
        ControlSessionRequestClose(Session);
    }
}

VOID
ControlSessionRequestClose(
    _In_ PCONTROL_SESSION Session)
{
    if (Session->CloseWorkItem != NULL) {
        WdfWorkItemEnqueue(Session->CloseWorkItem);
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
    Session->EventSlotId = 0;
    Session->NextEventSlotId = 0;
    Session->NextGeneration = 0;
    Session->PollRefs = 0;
    Session->ControlOps = 0;

    RtlZeroMemory(Session->EventCache, sizeof(Session->EventCache));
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
VOID
ControlSessionWaitChildren(
    _In_ PCONTROL_DEVICE Device)
{
    for (;;) {
        if (InterlockedCompareExchange(&Device->ChildrenAlive, 0, 0) == 0) {
            return;
        }
        KeClearEvent(&Device->ChildrenEvent);
        if (InterlockedCompareExchange(&Device->ChildrenAlive, 0, 0) == 0) {
            return;
        }
        KeWaitForSingleObject(&Device->ChildrenEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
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
    CONTROL_SESSION_STATE state;
    WDFREQUEST eventRequest = NULL;
    KIRQL oldIrql;
    ULONG index;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    state = Session->State;
    if (state == ControlSessionActive) {
        Session->State = ControlSessionClosing;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (state != ControlSessionActive) {
        if (state == ControlSessionClosing) {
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
     * No control-plane transaction may still be running when the rows are
     * swept; the state flip above rejects new ones.
     */
    ControlSessionWaitOps(Session);

    /* 1. Cold removal, one disk at a time. A Starting disk has no stable
       media and is rolled back without waiting for its child. */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        CONTROL_DISK_PHASE phase;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        phase = disk->Phase;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (phase == ControlDiskFree) {
            continue;
        }

        (VOID)ControlDiskColdRemove(disk, (phase != ControlDiskStarting), TRUE);
    }

    /* 2. Every child device is gone, including children a failed create
       reported and never waited for. */
    ControlSessionWaitChildren(device);

    /* 3. From here the observer work item can no longer reach this session. */
    KeAcquireSpinLock(&device->Lock, &oldIrql);
    device->Session = NULL;
    KeReleaseSpinLock(&device->Lock, oldIrql);

    ControlSessionWaitPollRefs(Session);

    /* 4. Withdraw internal event submissions and complete the application
       event slot as cancelled. */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        Session->Disks[index].EventArmed = FALSE;
    }
    eventRequest = Session->EventRequest;
    Session->EventRequest = NULL;
    Session->EventVa = NULL;
    Session->EventCapacity = 0;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (eventRequest != NULL) {
        WdfRequestComplete(eventRequest, STATUS_CANCELLED);
    }

    /* 5. Units were stopped and endpoints detached, so every slot owner is
       completed; wait for the counters rather than guessing. */
    ControlRuntimeWaitDrained(&Session->Runtime);

    ControlRuntimeTeardown(&Session->Runtime);

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (Session->Disks[index].EventBuffer != NULL) {
            ControlFree(Session->Disks[index].EventBuffer);
            Session->Disks[index].EventBuffer = NULL;
        }
    }

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->State = ControlSessionClosed;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    KeSetEvent(&Session->CloseDoneEvent, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* RemoveAllDisks                                                     */
/* ------------------------------------------------------------------ */

VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PCONTROL_DEVICE device;
    NTSTATUS status;
    ULONG index;

    if ((Input->Header.PayloadLength != 0) ||
        ((Input->Header.Flags & ~YUMEDISK_SESSION_CLOSE_FLAG) != 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    device = ControlGetDeviceContext(Session->Device);

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        CONTROL_DISK_PHASE phase;
        KIRQL oldIrql;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        phase = disk->Phase;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        if (phase == ControlDiskFree) {
            continue;
        }

        /* A disk another transaction already owns is left to that
           transaction; the close path sweeps whatever remains. A Starting
           disk belongs to a create transaction and is never taken here. */
        (VOID)ControlDiskColdRemove(disk,
                                    (phase != ControlDiskStarting),
                                    FALSE);
    }

    ControlSessionWaitChildren(device);

    ControlSessionEndOp(Session);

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
            response->Header.Status = STATUS_SUCCESS;
            response->Header.SessionId = ControlSessionGetId(Session);
            response->Header.TxId = Input->Header.TxId;
            response->Header.Flags = Input->Header.Flags;
        }
    }

    WdfRequestCompleteWithInformation(Request,
                                      STATUS_SUCCESS,
                                      (ULONG_PTR)YUMEDISK_MESSAGE_BASE_SIZE);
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

    ControlDiskFinalizeEject(context->Disk);
}
