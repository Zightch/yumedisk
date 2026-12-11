/*++
    session/session.c - session lifecycle, heartbeat and the single close
    path.

    Both close entries (file cleanup and watchdog) run ControlSessionClose.
    The Active -> Closing election picks exactly one owner; the owner performs
    the fixed teardown order and then signals CloseDoneEvent, which every
    other caller waits on with no deadline.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../device/device.h"
#include "../device/friendly_name.h"
#include "../transport/miniport/miniport.h"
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

/*
 * Debug-build only. The failure itself is always kept on the session; this
 * only makes the recorded reason visible in the debugger's log.
 */
static
VOID
ControlSessionTrace(
    _In_z_ const char *Reason,
    _In_ NTSTATUS Status)
{
#if DBG
    DbgPrint("[YumeDiskKMDF] session %s (status %08x)\n",
             Reason,
             (ULONG)Status);
#else
    UNREFERENCED_PARAMETER(Reason);
    UNREFERENCED_PARAMETER(Status);
#endif
}

static
ULONGLONG
ControlSessionGenerateId(
    VOID)
{
    /*
     * Timestamp ^ process ^ thread. Zero is never a session id: the miniport
     * treats zero as "no session" and only claims a non-zero value.
     */
    ULONGLONG id;

    id = (ULONGLONG)KeQueryInterruptTime();
    id ^= ((ULONGLONG)(ULONG_PTR)PsGetCurrentProcessId()) << 32;
    id ^= (ULONGLONG)(ULONG_PTR)PsGetCurrentThreadId();

    return (id == 0) ? 1 : id;
}

CTRL_SESSION_STATE
ControlSessionGetState(
    _In_ PCTRL_SESSION Session)
{
    KIRQL oldIrql;
    CTRL_SESSION_STATE state;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    state = Session->State;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return state;
}

NTSTATUS
ControlSessionStateStatus(
    _In_ CTRL_SESSION_STATE State)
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
    _In_ PCTRL_SESSION Session)
{
    KIRQL oldIrql;
    ULONGLONG id;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    id = Session->SessionId;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return id;
}

BOOLEAN
ControlSessionReserveEventSlot(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;
    BOOLEAN reserved = FALSE;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->EventRequest == NULL) {
        Session->EventRequest = Request;
        reserved = TRUE;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return reserved;
}

VOID
ControlSessionReleaseEventSlot(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    if (Session->EventRequest == Request) {
        Session->EventRequest = NULL;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
}

VOID
ControlSessionRecordDetachStatus(
    _In_ PCTRL_SESSION Session,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->DetachStatus = Status;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!NT_SUCCESS(Status)) {
        ControlSessionTrace("detach failed: miniport may still hold the endpoint",
                            Status);
    }
}

NTSTATUS
ControlSessionGetDetachStatus(
    _In_ PCTRL_SESSION Session)
{
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    status = Session->DetachStatus;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return status;
}

NTSTATUS
ControlSessionOpen(
    _In_ PCTRL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject)
{
    WDF_TIMER_CONFIG timerConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    KIRQL oldIrql;
    NTSTATUS status;

    KeInitializeSpinLock(&Session->Lock);
    KeInitializeEvent(&Session->CloseDoneEvent, NotificationEvent, FALSE);
    Session->State = ControlSessionInvalid;
    Session->SessionId = 0;
    Session->EventRequest = NULL;
    Session->LastHeartbeat = (LONG64)KeQueryInterruptTime();
    Session->WatchdogTimer = NULL;
    Session->CloseWorkItem = NULL;
    Session->Device = Device;
    Session->SubmitRoutine = 0;
    Session->MiniportContext = 0;
    Session->EndpointAttached = FALSE;
    Session->DetachStatus = STATUS_SUCCESS;

    status = ControlRuntimeInitialize(&Session->Runtime);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    Session->SessionId = ControlSessionGenerateId();

    status = ControlMiniportOpen(Session);
    if (!NT_SUCCESS(status)) {
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    status = ControlMiniportAttach(Session);
    if (!NT_SUCCESS(status)) {
        if (status == STATUS_DEVICE_BUSY) {
            /*
             * Attach answers DEVICE_BUSY only while the miniport still owns
             * an endpoint, and nothing else in that path produces it: the
             * previous session's DetachControl did not take effect (that
             * session kept the error in its own DetachStatus). Return the
             * status as-is; there is nothing to retry here.
             */
            ControlSessionTrace("attach refused: previous endpoint not detached",
                                status);
        }
        ControlMiniportClose(Session);
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    /*
     * The watchdog only reads the clock and enqueues the close work item, so
     * it can stay a DISPATCH-level timer; the work item runs the close path
     * at PASSIVE.
     */
    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerConfig,
                                   ControlEvtWatchdogTimer,
                                   CONTROL_WATCHDOG_PERIOD_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfTimerCreate(&timerConfig, &attributes, &Session->WatchdogTimer);
    if (!NT_SUCCESS(status)) {
        ControlSessionRecordDetachStatus(Session,
                                         ControlMiniportDetach(Session));
        ControlMiniportClose(Session);
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    WDF_WORKITEM_CONFIG_INIT(&workItemConfig, ControlEvtCloseWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfWorkItemCreate(&workItemConfig,
                               &attributes,
                               &Session->CloseWorkItem);
    if (!NT_SUCCESS(status)) {
        ControlSessionRecordDetachStatus(Session,
                                         ControlMiniportDetach(Session));
        ControlMiniportClose(Session);
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    WdfTimerStart(Session->WatchdogTimer,
                  WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->State = ControlSessionActive;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return STATUS_SUCCESS;
}

static
VOID
ControlSessionSendCleanup(
    _In_ PCTRL_SESSION Session)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;

    buffer = ControlMiniportAllocateMessage(YUMEDISK_MESSAGE_BASE_SIZE);
    if (buffer == NULL) {
        return;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE;
    message->Header.Command = YumeDiskCommandRemoveAllDisks;
    message->Header.SessionId = ControlSessionGetId(Session);
    message->Header.Flags = YUMEDISK_SESSION_CLOSE_FLAG;
    message->Header.PayloadLength = 0;

    /* Sent once; the result is not retried and not treated as a gate. The
       miniport's sweep is what completes the outstanding slot owners. */
    (VOID)ControlMiniportSend(Session, buffer, YUMEDISK_MESSAGE_BASE_SIZE);

    ControlMiniportFreeMessage(buffer);
}

VOID
ControlSessionClose(
    _In_ PCTRL_SESSION Session)
{
    KIRQL oldIrql;
    BOOLEAN owner;
    NTSTATUS detachStatus;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    owner = (Session->State == ControlSessionActive);
    if (owner) {
        Session->State = ControlSessionClosing;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!owner) {
        /* The owner signals CloseDoneEvent as its last act. */
        KeWaitForSingleObject(&Session->CloseDoneEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
        return;
    }

    /* 1. Closing already rejects new admissions; stop our own watchdog. */
    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
    }
    /* 2. One cleanup command; the miniport sweep retires every slot owner. */
    ControlSessionSendCleanup(Session);

    /* 3/4/5. One aggregate event: every decrement re-evaluates the three
       counts, and the decrement that leaves all of them at zero sets it. */
    ControlRuntimeWaitDrained(&Session->Runtime);

    /* No create can be registering a name any more; drop the pending ones so
       a disk interface arriving after the close applies nothing stale. */
    ControlFriendlyNameCancelAll(ControlGetDeviceContext(Session->Device));

    ControlRuntimeTeardown(&Session->Runtime);

    /* 6/7. Endpoint first, then the miniport reference. */
    detachStatus = ControlMiniportDetach(Session);
    if (!NT_SUCCESS(detachStatus)) {
        /*
         * Keep the failure on the session: the miniport may still own the
         * endpoint, and this is the recorded cause of the DEVICE_BUSY the
         * next open will see. The close still completes, so the file object
         * is never held hostage by a detach that cannot be retried.
         */
        ControlSessionRecordDetachStatus(Session, detachStatus);
    }
    ControlMiniportClose(Session);

    /* 8. Closed. Late heartbeat or watchdog callers only see the election. */
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->State = ControlSessionClosed;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    KeSetEvent(&Session->CloseDoneEvent, IO_NO_INCREMENT, FALSE);
}

VOID
ControlSessionHeartbeat(
    _In_ PCTRL_SESSION Session)
{
    InterlockedExchange64(&Session->LastHeartbeat, (LONG64)KeQueryInterruptTime());

    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
        WdfTimerStart(Session->WatchdogTimer,
                      WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));
    }
}

static
VOID
ControlEvtWatchdogTimer(
    _In_ WDFTIMER Timer)
{
    PCTRL_SESSION session;
    ULONGLONG now;
    ULONGLONG last;

    session = ControlGetSessionContext(WdfTimerGetParentObject(Timer));
    if (session == NULL) {
        return;
    }

    if (ControlSessionGetState(session) != ControlSessionActive) {
        return;
    }

    /* Read the heartbeat first: a heartbeat that lands between the two reads
       then only makes the difference smaller, never negative. */
    last = (ULONGLONG)InterlockedCompareExchange64(&session->LastHeartbeat, 0, 0);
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
    PCTRL_SESSION session;

    session = ControlGetSessionContext(WdfWorkItemGetParentObject(WorkItem));
    if (session == NULL) {
        return;
    }

    ControlSessionClose(session);
}
