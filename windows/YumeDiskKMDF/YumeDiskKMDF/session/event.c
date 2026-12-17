/* Session->Lock serializes urgent stop decisions and removal delivery. */
#include "../bus/disk.h"
#include "../control/message.h"
#include "../transport/runtime.h"
#include "event.h"
#include "session.h"

/* ------------------------------------------------------------------ */
/* Pending lifecycle records                                          */
/* ------------------------------------------------------------------ */

#define CONTROL_STOP_RESPONSE_MS 3000u

struct _CONTROL_STOP_WAIT {
    LIST_ENTRY Link;
    KEVENT Done;
    PKEVENT AbortEvent;
    NTSTATUS Status;
    WDFREQUEST Approval;
    PVOID Output;
    YUMEDISK_DISK_EVENT Record;
};

static YUMEDISK_DISK_EVENT *
ControlSessionPendingFindLocked(_In_ PCONTROL_SESSION Session, _In_ ULONG DiskId)
{
    ULONG index;
    for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; ++index) {
        if (Session->EventPending[index].DiskHandle == DiskId) {
            return &Session->EventPending[index];
        }
    }
    return NULL;
}

BOOLEAN
ControlSessionPendingEventLocked(_In_ PCONTROL_SESSION Session, _In_ ULONG DiskId)
{
    return ControlSessionPendingFindLocked(Session, DiskId) != NULL;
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

/* Caller holds Session->Lock. A stop worker owns its record and unlinks it
   on wake. Even a fast resume must not redeliver the interrupted attempt. */
VOID
ControlSessionAbortStopsLocked(_In_ PCONTROL_SESSION Session)
{
    ULONG i;
    for (i = 0; i < CONTROL_MAX_DISKS; ++i) {
        CONTROL_STOP_WAIT *stop = Session->Disks[i].Stop;
        if (stop != NULL && stop->Status == STATUS_PENDING) {
            stop->Status = STATUS_CANCELLED;
            KeSetEvent(&stop->Done, IO_NO_INCREMENT, FALSE);
        }
    }
}

/* Session->Lock. SCSI can signal abort before the waiting worker gets the
   lock back. Neither delivery nor acceptance may revive that attempt. */
static BOOLEAN
ControlStopLiveLocked(_In_opt_ PCONTROL_DISK Disk, _In_ CONTROL_STOP_WAIT *Stop)
{
    return Disk && Disk->Stop == Stop && ControlDiskIsPublishedLocked(Disk) &&
        !Disk->ChildGone && Stop->Status == STATUS_PENDING &&
        !KeReadStateEvent(Stop->AbortEvent) &&
        KeQueryUnbiasedInterruptTime() < Stop->Record.Deadline;
}

/* Equal-priority attempts are FIFO. A cancelled post consumes nothing. */
static WDFREQUEST
ControlSessionMatchPendingLocked(_In_ PCONTROL_SESSION Session)
{
    PLIST_ENTRY link;
    ULONG index;
    WDFREQUEST request;
    if (Session->State != ControlSessionActive || Session->EventRequest == NULL) {
        return NULL;
    }
    for (link = Session->UrgentStops.Flink; link != &Session->UrgentStops; link = link->Flink) {
        CONTROL_STOP_WAIT *stop = CONTAINING_RECORD(link, CONTROL_STOP_WAIT, Link);
        PCONTROL_DISK disk = ControlSessionFindDiskLocked(Session, stop->Record.DiskHandle);
        if (!ControlStopLiveLocked(disk, stop)) continue;
        request = ControlSessionClaimEventLocked(Session, &stop->Record);
        if (request != NULL) {
            RemoveEntryList(link);
            InitializeListHead(link);
        }
        return request;
    }
    for (index = 0; index < CONTROL_EVENT_PENDING_SIZE; ++index) {
        YUMEDISK_DISK_EVENT *entry = &Session->EventPending[index];
        if (!entry->DiskHandle) continue;
        /* Only published disks emit DeviceRemoved, after detach. */
        request = ControlSessionClaimEventLocked(Session, entry);
        if (request) RtlZeroMemory(entry, sizeof(*entry));
        return request;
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

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record)
{
    KIRQL oldIrql;
    WDFREQUEST request;
    NTSTATUS status = STATUS_SUCCESS;
    YUMEDISK_DISK_EVENT *entry;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->State != ControlSessionActive) {
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        return;
    }
    entry = ControlSessionPendingFindLocked(Session, Record->DiskHandle);
    if (!entry) entry = ControlSessionPendingFindLocked(Session, 0);
    if (entry) {
        *entry = *Record;
        request = ControlSessionMatchPendingLocked(Session);
    } else {
        status = STATUS_INSUFFICIENT_RESOURCES;
        request = ControlSessionBreakLocked(Session);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    ControlSessionCompleteEvent(request, status);
}

/* The child flush worker owns the stack record until unlink. RemoveUnit and
   adapter stop signal AbortEvent before joining that worker. No lock spans
   the application wait. The PDO keeps the row alive until the worker exits. */
LONG
ControlSessionRequestStop(UINT64 Context, UINT64 Generation, ULONG Attempt,
                          UINT64 Deadline, UINT64 AbortEvent,
                          UINT64 *ReplyContext, UINT64 *ReplyToken)
{
    PCONTROL_DISK disk = (PCONTROL_DISK)(ULONG_PTR)Context;
    PCONTROL_SESSION session = disk->Session;
    CONTROL_STOP_WAIT stop;
    PKEVENT abort = (PKEVENT)(ULONG_PTR)AbortEvent;
    PVOID objects[] = { &stop.Done, abort };
    UINT64 now = KeQueryUnbiasedInterruptTime();
    UINT64 limit = now + CONTROL_STOP_RESPONSE_MS * 10000ull;
    WDFREQUEST request;
    KIRQL irql;
    LARGE_INTEGER timeout;
    NTSTATUS result;

    if (Deadline <= now) return STATUS_IO_TIMEOUT;
    RtlZeroMemory(&stop, sizeof(stop));
    KeInitializeEvent(&stop.Done, NotificationEvent, FALSE);
    stop.AbortEvent = abort;
    stop.Status = STATUS_PENDING;
    stop.Record.EventKind = YumeDiskDiskEventStopRequest;
    stop.Record.Flags = Attempt;
    stop.Record.Deadline = min(limit, Deadline);

    KeAcquireSpinLock(&session->Lock, &irql);
    if (session->PowerPaused || session->State != ControlSessionActive || disk->Generation != Generation ||
        !ControlDiskIsPublishedLocked(disk) || disk->Stop != NULL || disk->ChildGone) {
        KeReleaseSpinLock(&session->Lock, irql);
        return STATUS_CANCELLED;
    }
    stop.Record.DiskHandle = disk->Id;
    disk->Stop = &stop;
    InsertTailList(&session->UrgentStops, &stop.Link);
    request = ControlSessionMatchPendingLocked(session);
    KeReleaseSpinLock(&session->Lock, irql);
    ControlSessionCompleteEvent(request, STATUS_SUCCESS);

    /* A relative wait can wake early. Only the shared awake-time deadline
       expires the attempt. Never grant a fresh budget after resume. */
    do {
        now = KeQueryUnbiasedInterruptTime();
        if (now >= stop.Record.Deadline) {
            result = STATUS_TIMEOUT;
            break;
        }
        timeout.QuadPart = -(LONGLONG)(stop.Record.Deadline - now);
        result = KeWaitForMultipleObjects(2, objects, WaitAny, Executive, KernelMode, FALSE, &timeout, NULL);
    } while (result == STATUS_TIMEOUT);
    KeAcquireSpinLock(&session->Lock, &irql);
    if (!IsListEmpty(&stop.Link)) RemoveEntryList(&stop.Link);
    disk->Stop = NULL;
    if (stop.Status != STATUS_PENDING) {
        result = stop.Status;
    } else {
        result = result == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT : STATUS_CANCELLED;
    }
    KeReleaseSpinLock(&session->Lock, irql);
    if (result == STATUS_SUCCESS) {
        NT_ASSERT(stop.Approval != NULL);
        *ReplyContext = (UINT64)(ULONG_PTR)stop.Approval;
        *ReplyToken = (UINT64)(ULONG_PTR)stop.Output;
    }
    return result;
}

/* The worker returns the mapped reply directly. No disk lookup or second
   admission after commit, even when close has already claimed the row. */
VOID
ControlSessionCompleteStop(UINT64 Context, UINT64 Token, LONG Status)
{
    ControlMessageFinishShort((WDFREQUEST)(ULONG_PTR)Context, (PVOID)(ULONG_PTR)Token, Status);
}

VOID
ControlSessionStopResponse(_In_ PCONTROL_SESSION Session, _In_ WDFREQUEST Request,
                           _In_ PYUMEDISK_MESSAGE Input, _In_ PVOID Output)
{
    const YUMEDISK_STOP_RESPONSE *response = (const YUMEDISK_STOP_RESPONSE *)Input->Payload;
    KIRQL irql;
    PCONTROL_DISK disk;
    CONTROL_STOP_WAIT *stop;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    ControlMessagePrepareShort(Session, Input, Output, TRUE);
    KeAcquireSpinLock(&Session->Lock, &irql);
    disk = ControlSessionFindDiskLocked(Session, Input->Header.DiskHandle);
    stop = disk ? disk->Stop : NULL;
    if (Session->State == ControlSessionActive && stop && IsListEmpty(&stop->Link) &&
        response->Attempt == stop->Record.Flags &&
        (response->Status == STATUS_SUCCESS || response->Status == STATUS_CANCELLED ||
         response->Status == STATUS_UNSUCCESSFUL) &&
        ControlStopLiveLocked(disk, stop)) {
        /* Only approval transfers completion. No application wait remains. */
        if (response->Status == STATUS_SUCCESS) {
            stop->Approval = Request;
            stop->Output = Output;
            status = STATUS_PENDING;
        } else {
            status = STATUS_SUCCESS;
        }
        stop->Status = response->Status == STATUS_CANCELLED
            ? STATUS_UNABLE_TO_UNLOAD_MEDIA : response->Status;
        KeSetEvent(&stop->Done, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&Session->Lock, irql);
    if (status != STATUS_PENDING) ControlMessageFinishShort(Request, Output, status);
}

NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation)
{
    KIRQL oldIrql;
    WDFREQUEST prepare;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->PowerPaused || Session->State != ControlSessionActive ||
        Disk->Generation != Generation ||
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
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    WdfRequestComplete(prepare, STATUS_SUCCESS);
    return STATUS_SUCCESS;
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
    if (posted->SessionId != Input->Header.SessionId || posted->SlotId == 0 ||
        posted->SlotId != Input->Header.TxId || posted->DiskHandle || posted->Reserved0 ||
        posted->KernelVa || posted->Capacity || posted->Flags) {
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

    cachedRequest = ControlSessionMatchPendingLocked(Session);
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    ControlSessionCompleteEvent(cachedRequest, STATUS_SUCCESS);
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

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    NT_ASSERT(IsListEmpty(&Session->UrgentStops));
    eventRequest = ControlSessionClaimEventLocked(Session, NULL);
    RtlZeroMemory(Session->EventPending, sizeof(Session->EventPending));
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (eventRequest != NULL) {
        WdfRequestComplete(eventRequest, STATUS_CANCELLED);
    }
}
