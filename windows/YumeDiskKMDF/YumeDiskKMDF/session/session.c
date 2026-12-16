/* Session identity, transaction admission, heartbeat and close election.
   The close owner drains disk slots before unpublishing the session. */
#include "../bus/disk.h"
#include "../device/device.h"
#include "../control/message.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "event.h"
#include "session.h"

#define CONTROL_WATCHDOG_PERIOD_MS 10000u
/* KeQueryUnbiasedInterruptTime counts awake time in 100 ns units. */
#define CONTROL_HEARTBEAT_TIMEOUT_100NS (10ull * 1000ull * 1000ull * 10ull)

static
VOID
ControlEvtWatchdogTimer(
    _In_ WDFTIMER Timer);

static
VOID
ControlEvtCloseWorkItem(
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

/* Caller holds Session->Lock. Finds the live row for a disk id; NULL when the
   row was already released (a cached lifecycle record may outlive it). */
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

PCONTROL_DISK
ControlSessionFindDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskHandle,
    _Out_opt_ PULONG64 Generation)
{
    KIRQL oldIrql;
    PCONTROL_DISK disk;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    disk = ControlSessionFindDiskLocked(Session, DiskHandle);
    if ((disk != NULL) && (Generation != NULL)) {
        /* Snapshot the identity in the same critical section that found the
           row; callers compare this value instead of re-reading the field. */
        *Generation = disk->Generation;
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return disk;
}

/* Caller holds Session->Lock. External removal may also finish in Broken.
   Closing transfers all remaining rows to the close owner. */
NTSTATUS
ControlSessionBeginOpLocked(_In_ PCONTROL_SESSION Session, _In_ BOOLEAN External)
{
    if ((Session->State != ControlSessionActive) &&
        !(External && Session->State == ControlSessionBroken)) {
        return ControlSessionStateStatus(Session->State);
    }
    ControlDrainAcquireLocked(&Session->ControlOps);
    return STATUS_SUCCESS;
}

NTSTATUS
ControlSessionBeginOp(_In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    NTSTATUS status;
    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    status = ControlSessionBeginOpLocked(Session, FALSE);
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    return status;
}

VOID
ControlSessionEndOp(_In_ PCONTROL_SESSION Session)
{
    ControlDrainRelease(&Session->ControlOps);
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
/* Heartbeat                                                           */
/* ------------------------------------------------------------------ */

VOID
ControlSessionHeartbeat(
    _In_ PCONTROL_SESSION Session)
{
    InterlockedExchange64(&Session->LastHeartbeat,
                          (LONG64)KeQueryUnbiasedInterruptTime());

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
    ControlDrainInitialize(&Session->BusRefs, &deviceContext->Lock);
    ControlDrainInitialize(&Session->ControlOps, &Session->Lock);

    Session->State = ControlSessionInvalid;
    Session->SessionId = 0;
    Session->Device = Device;
    Session->CleanupFile = NULL;
    Session->LastHeartbeat = (LONG64)KeQueryUnbiasedInterruptTime();
    Session->WatchdogTimer = NULL;
    Session->CloseWorkItem = NULL;

    Session->EventRequest = NULL;
    Session->EventVa = NULL;
    Session->NextEventSlotId = 0;
    Session->CloseFailure = STATUS_SUCCESS;

    RtlZeroMemory(Session->EventPending, sizeof(Session->EventPending));
    RtlZeroMemory(Session->Disks, sizeof(Session->Disks));

    ControlRuntimeInitialize(Session);

    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        status = ControlDiskInitialize(&Session->Disks[index], Session, FileObject);
        if (!NT_SUCCESS(status)) {
            break;
        }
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
        ControlRuntimeTeardown(&Session->Runtime);
        return status;
    }

    Session->SessionId = ControlSessionGenerateId();

    KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
    NT_ASSERT(deviceContext->Admission == ControlDeviceOpening);
    if (!deviceContext->HardwareReady) {
        KeReleaseSpinLock(&deviceContext->Lock, oldIrql);
        ControlRuntimeTeardown(&Session->Runtime);
        return STATUS_DEVICE_BUSY;
    }
    Session->State = ControlSessionActive;
    deviceContext->BusDetached = FALSE;
    deviceContext->Session = Session;
    deviceContext->Admission = ControlDeviceActive;
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);

    WdfTimerStart(Session->WatchdogTimer,
                  WDF_REL_TIMEOUT_IN_MS(CONTROL_WATCHDOG_PERIOD_MS));

    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Close                                                               */
/* ------------------------------------------------------------------ */

/* Device -> session is the sole nested lock order. The last handle must
   close admission before returning, even if the worker has not run yet. */
static BOOLEAN
ControlSessionElectClose(_In_ PCONTROL_SESSION Session, _In_opt_ PFILE_OBJECT File)
{
    PCONTROL_DEVICE device = ControlGetDeviceContext(Session->Device);
    KIRQL oldIrql;
    BOOLEAN elected = FALSE;

    KeAcquireSpinLock(&device->Lock, &oldIrql);
    KeAcquireSpinLockAtDpcLevel(&Session->Lock);
    if (Session->State == ControlSessionActive || Session->State == ControlSessionBroken) {
        NT_ASSERT(device->Session == Session);
        device->Admission = ControlDeviceClosing;
        Session->State = ControlSessionClosing;
        elected = TRUE;
    }
    if (File != NULL && Session->State == ControlSessionClosing && Session->CleanupFile == NULL) {
        ObReferenceObject(File);
        Session->CleanupFile = File;
    }
    KeReleaseSpinLockFromDpcLevel(&Session->Lock);
    KeReleaseSpinLock(&device->Lock, oldIrql);
    return elected;
}

VOID
ControlSessionCleanup(_In_ PCONTROL_SESSION Session, _In_ PFILE_OBJECT File)
{
    if (ControlSessionElectClose(Session, File)) {
        WdfWorkItemEnqueue(Session->CloseWorkItem);
    }
}

static VOID
ControlSessionDrain(_In_ PCONTROL_SESSION Session)
{
    PCONTROL_DEVICE device = ControlGetDeviceContext(Session->Device);
    PFILE_OBJECT cleanupFile;
    KIRQL oldIrql;
    ULONG index;
    NTSTATUS failure;

    if (Session->WatchdogTimer != NULL) {
        WdfTimerStop(Session->WatchdogTimer, FALSE);
    }

    /* 1. No new rows can be allocated. Wake both create waits while the
       transaction still owns rollback. Complete PrepareReady outside the lock. */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        PCONTROL_DISK disk = &Session->Disks[index];
        ULONG64 generation;

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        generation = disk->Generation;
        if ((disk->Phase == ControlDiskStarting) || (disk->Phase == ControlDiskConfiguring)) {
            if (disk->StartStatus == STATUS_PENDING) {
                disk->StartStatus = STATUS_DEVICE_NOT_READY;
            }
            KeSetEvent(&disk->StartEvent, IO_NO_INCREMENT, FALSE);
        }
        KeReleaseSpinLock(&Session->Lock, oldIrql);
        if (generation != 0) {
            ControlDiskCancelPrepare(disk, generation);
        }
    }

    /*
     * 2. Every control transaction has finished: creates rolled back and
     *    removes/eject finalizers released their rows.
     */
    ControlDrainWait(&Session->ControlOps);

    /* 3. Stop every unit and drain its endpoint callbacks before unpublishing. */
    failure = ControlDiskRemoveAll(Session, TRUE);

    /* 4. Unpublish before draining the remaining bus callbacks. */
    KeAcquireSpinLock(&device->Lock, &oldIrql);
    device->BusDetached = TRUE;
    KeReleaseSpinLock(&device->Lock, oldIrql);

    ControlDrainWait(&Session->BusRefs);

    /* 5. End the application event channel after all bus callbacks leave. */
    ControlSessionCloseEvents(Session);

    /* 6. Disk slots are drained, including cancel-owned requests. A short
       command admitted before close can still be leaving its handler. */
    ControlDrainWait(&Session->Runtime.InFlight);
    ControlRuntimeTeardown(&Session->Runtime);

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    Session->CloseFailure = failure;
    Session->State = ControlSessionClosed;
    cleanupFile = Session->CleanupFile;
    Session->CleanupFile = NULL;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    ControlDeviceFinishClose(device);
    KeSetEvent(&Session->CloseDoneEvent, IO_NO_INCREMENT, FALSE);
    if (cleanupFile != NULL) {
        /* FileClose flushes this work item, so never run it inline here. */
        ObDereferenceObjectDeferDelete(cleanupFile);
    }
}

/* ------------------------------------------------------------------ */
/* RemoveAllDisks                                                     */
/* ------------------------------------------------------------------ */

VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    NTSTATUS failure;
    NTSTATUS status;
    KIRQL oldIrql;

    if ((Input->Header.PayloadLength != 0) ||
        ((Input->Header.Flags & ~YUMEDISK_SESSION_CLOSE_FLAG) != 0)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    FALSE,
                                    STATUS_INVALID_PARAMETER);
        return;
    }

    /*
     * The CLOSE flag runs the one close election, not a second removal path.
     * It also completes a pending application event slot as CANCELLED, so the
     * application can join its event thread immediately after this call.
     */
    if ((Input->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0) {
        if (ControlSessionElectClose(Session, NULL)) {
            ControlSessionDrain(Session);
        } else if (ControlSessionGetState(Session) == ControlSessionClosing) {
            KeWaitForSingleObject(&Session->CloseDoneEvent, Executive, KernelMode, FALSE, NULL);
        }

        KeAcquireSpinLock(&Session->Lock, &oldIrql);
        failure = Session->CloseFailure;
        KeReleaseSpinLock(&Session->Lock, oldIrql);

        ControlMessageCompleteShort(Session, Request, Input, Output, FALSE, failure);
        return;
    }

    status = ControlSessionBeginOp(Session);
    if (!NT_SUCCESS(status)) {
        ControlMessageCompleteShort(Session,
                                    Request,
                                    Input,
                                    Output,
                                    FALSE,
                                    status);
        return;
    }

    failure = ControlDiskRemoveAll(Session, FALSE);
    ControlSessionEndOp(Session);

    ControlMessageCompleteShort(Session, Request, Input, Output, FALSE, failure);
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
    /*
     * 用不含睡眠的时钟：S3/S4 期间心跳线程也停着，睡眠时间不能算成
     * "宿主没发心跳"；恢复后只累计清醒时间，睡眠恢复不触发关闭。
     */
    now = KeQueryUnbiasedInterruptTime();
    if ((now >= last) && ((now - last) >= CONTROL_HEARTBEAT_TIMEOUT_100NS) &&
        ControlSessionElectClose(session, NULL)) {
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

    ControlSessionDrain(session);
}
