#include "session.h"

#include "..\device\friendly_name.h"
#include "..\transport\runtime.h"
#include "..\transport\transport.h"

#define CTRL_SESSION_WATCHDOG_TIMEOUT_MS 10000u
#define CTRL_SESSION_LOCKED_STATUS STATUS_FILE_LOCK_CONFLICT
#define CTRL_SESSION_CLOSING_STATUS STATUS_DELETE_PENDING

EVT_WDF_TIMER ControlEvtSessionWatchdogTimer;

static
LONGLONG
ControlSessionQueryTick(
    VOID
)
{
    LARGE_INTEGER tick;

    KeQuerySystemTimePrecise(&tick);
    return tick.QuadPart;
}

static
UINT64
ControlGenerateSessionId(
    VOID
)
{
    return ((UINT64)ControlSessionQueryTick()) ^ (UINT64)(ULONG_PTR)PsGetCurrentProcessId();
}

static
NTSTATUS
ControlSessionCreateResources(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ WDFFILEOBJECT FileObject
)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timerConfig;
    NTSTATUS status;

    if (FileContext->SessionLock == NULL) {
        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = FileObject;
        status = WdfWaitLockCreate(&attributes, &FileContext->SessionLock);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = FileObject;
        status = WdfSpinLockCreate(&attributes, &FileContext->PendingEventSlotLock);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        KeInitializeEvent(&FileContext->InFlightZeroEvent, NotificationEvent, TRUE);
        FileContext->InFlightRequestCount = 0;
        KeInitializeEvent(&FileContext->PendingSlotZeroEvent, NotificationEvent, TRUE);
        FileContext->PendingSlotCount = 0;
        RtlZeroMemory(FileContext->PendingEventSlots, sizeof(FileContext->PendingEventSlots));
        InterlockedExchange(&FileContext->State, CtrlSessionStateInvalid);
        FileContext->TransportRuntime = NULL;
        FileContext->ControlSubmitRoutine = 0ull;
        FileContext->ControlMiniportContext = 0ull;
    }

    if (FileContext->WatchdogTimer == NULL) {
        WDF_TIMER_CONFIG_INIT(&timerConfig, ControlEvtSessionWatchdogTimer);
        timerConfig.AutomaticSerialization = FALSE;

        WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
        attributes.ParentObject = FileObject;
        attributes.ExecutionLevel = WdfExecutionLevelPassive;
        status = WdfTimerCreate(&timerConfig, &attributes, &FileContext->WatchdogTimer);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlSessionMapStateStatus(
    _In_ CTRL_SESSION_STATE State
)
{
    switch (State) {
    case CtrlSessionStateLocked:
        return CTRL_SESSION_LOCKED_STATUS;
    case CtrlSessionStateClosing:
    case CtrlSessionStateClosed:
        return CTRL_SESSION_CLOSING_STATUS;
    case CtrlSessionStateActive:
        return STATUS_SUCCESS;
    default:
        return STATUS_DEVICE_NOT_READY;
    }
}

static
NTSTATUS
ControlSessionEnterLocked(
    _In_ PCTRL_FILE_CONTEXT FileContext,
    _Out_opt_ UINT64* SessionId
)
{
    NTSTATUS status;

    status = ControlSessionMapStateStatus((CTRL_SESSION_STATE)FileContext->State);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (FileContext->MiniportHandle == NULL || FileContext->SessionId == 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (SessionId != NULL) {
        *SessionId = FileContext->SessionId;
    }

    return STATUS_SUCCESS;
}

static
VOID
ControlSessionReferenceIo(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    if (InterlockedIncrement(&FileContext->InFlightRequestCount) == 1) {
        KeClearEvent(&FileContext->InFlightZeroEvent);
    }
}

static
VOID
ControlSessionReferencePendingSlot(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    if (InterlockedIncrement(&FileContext->PendingSlotCount) == 1) {
        KeClearEvent(&FileContext->PendingSlotZeroEvent);
    }
}

static
VOID
ControlSessionDrainCounter(
    _Inout_ volatile LONG* Counter,
    _Inout_ PKEVENT ZeroEvent
)
{
    while (InterlockedCompareExchange((volatile LONG*)Counter, 0, 0) != 0) {
        KeWaitForSingleObject(ZeroEvent, Executive, KernelMode, FALSE, NULL);
    }
}

static
VOID
ControlSessionDrainInFlightIo(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    ControlSessionDrainCounter(&FileContext->InFlightRequestCount, &FileContext->InFlightZeroEvent);
}

static
VOID
ControlSessionDrainPendingSlots(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    ControlSessionDrainCounter(&FileContext->PendingSlotCount, &FileContext->PendingSlotZeroEvent);
}

static
VOID
ControlSessionReleaseDeviceOpen(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ WDFFILEOBJECT FileObject
)
{
    WdfSpinLockAcquire(Context->OpenLock);
    if (Context->OpenCount != 0 && Context->OpenFileObject == FileObject) {
        Context->OpenCount = 0;
        Context->OpenFileObject = NULL;
    }
    WdfSpinLockRelease(Context->OpenLock);
}

VOID
ControlEvtSessionWatchdogTimer(
    _In_ WDFTIMER Timer
)
{
    WDFFILEOBJECT fileObject;
    PCTRL_FILE_CONTEXT fileContext;
    LONGLONG nowTick;
    LONGLONG elapsedTick;

    fileObject = (WDFFILEOBJECT)WdfTimerGetParentObject(Timer);
    fileContext = ControlGetFileContext(fileObject);
    if (fileContext->SessionLock == NULL) {
        return;
    }

    WdfWaitLockAcquire(fileContext->SessionLock, NULL);
    if (fileContext->State != CtrlSessionStateActive ||
        fileContext->MiniportHandle == NULL ||
        fileContext->SessionId == 0) {
        WdfWaitLockRelease(fileContext->SessionLock);
        return;
    }

    nowTick = ControlSessionQueryTick();
    elapsedTick = nowTick - fileContext->LastHeartbeatTick;
    if (elapsedTick < ((LONGLONG)CTRL_SESSION_WATCHDOG_TIMEOUT_MS * 10000ll)) {
        WdfWaitLockRelease(fileContext->SessionLock);
        return;
    }

    InterlockedExchange(&fileContext->State, CtrlSessionStateLocked);
    WdfWaitLockRelease(fileContext->SessionLock);

    ControlTransportRuntimeBeginClose(fileContext);
    ControlSendSessionCleanup(fileContext);
    ControlSessionDrainInFlightIo(fileContext);
    ControlTransportRuntimeStop(fileContext);
    ControlSessionDrainPendingSlots(fileContext);
    ControlCloseMiniportHandle(fileContext);

    WdfTimerStop(Timer, FALSE);
}

VOID
ControlSessionInitialize(
    _Out_ PCTRL_DEVICE_CONTEXT Context
)
{
    Context->OpenCount = 0;
    Context->OpenFileObject = NULL;
}

NTSTATUS
ControlSessionTryOpen(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ WDFFILEOBJECT FileObject,
    _Out_opt_ UINT64* SessionId
)
{
    NTSTATUS status;
    PCTRL_FILE_CONTEXT fileContext;
    HANDLE handle;
    PFILE_OBJECT fileObject;
    PDEVICE_OBJECT deviceObject;
    UINT64 sessionId;

    fileContext = ControlGetFileContext(FileObject);
    handle = NULL;
    fileObject = NULL;
    deviceObject = NULL;
    sessionId = 0;

    WdfSpinLockAcquire(Context->OpenLock);
    if (Context->OpenCount != 0) {
        WdfSpinLockRelease(Context->OpenLock);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return STATUS_SHARING_VIOLATION;
    }

    Context->OpenCount = 1;
    Context->OpenFileObject = FileObject;
    WdfSpinLockRelease(Context->OpenLock);

    status = ControlSessionCreateResources(fileContext, FileObject);
    if (!NT_SUCCESS(status)) {
        ControlSessionReleaseDeviceOpen(Context, FileObject);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return status;
    }

    status = ControlOpenMiniportHandle(&handle, &fileObject, &deviceObject);
    if (!NT_SUCCESS(status)) {
        ControlSessionReleaseDeviceOpen(Context, FileObject);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return status;
    }

    sessionId = ControlGenerateSessionId();

    WdfWaitLockAcquire(fileContext->SessionLock, NULL);
    fileContext->MiniportHandle = handle;
    fileContext->MiniportFileObject = fileObject;
    fileContext->MiniportDeviceObject = deviceObject;
    fileContext->SessionId = sessionId;
    fileContext->LastHeartbeatTick = ControlSessionQueryTick();
    InterlockedExchange(&fileContext->State, CtrlSessionStateInvalid);
    WdfWaitLockRelease(fileContext->SessionLock);

    status = ControlTransportRuntimeStart(fileContext, FileObject);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(fileContext);
        fileContext->SessionId = 0;
        fileContext->LastHeartbeatTick = 0;
        InterlockedExchange(&fileContext->State, CtrlSessionStateInvalid);
        WdfWaitLockRelease(fileContext->SessionLock);
        ControlSessionReleaseDeviceOpen(Context, FileObject);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return status;
    }

    /* Slots do not run without the direct endpoint, so a failed attach is a
       failed session rather than a session on the slow path. */
    status = ControlAttachMiniportEndpoint(fileContext);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeStop(fileContext);
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(fileContext);
        fileContext->SessionId = 0;
        fileContext->LastHeartbeatTick = 0;
        InterlockedExchange(&fileContext->State, CtrlSessionStateInvalid);
        WdfWaitLockRelease(fileContext->SessionLock);
        ControlSessionReleaseDeviceOpen(Context, FileObject);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return status;
    }

    WdfWaitLockAcquire(fileContext->SessionLock, NULL);
    InterlockedExchange(&fileContext->State, CtrlSessionStateActive);
    WdfWaitLockRelease(fileContext->SessionLock);

    WdfTimerStart(fileContext->WatchdogTimer, WDF_REL_TIMEOUT_IN_MS(CTRL_SESSION_WATCHDOG_TIMEOUT_MS));

    if (SessionId != NULL) {
        *SessionId = sessionId;
    }

    return STATUS_SUCCESS;
}

VOID
ControlSessionCleanup(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ WDFFILEOBJECT FileObject
)
{
    PCTRL_FILE_CONTEXT fileContext;

    fileContext = ControlGetFileContext(FileObject);

    ControlFriendlyNameCancelAll(
        ControlGetContext(WdfFileObjectGetDevice(FileObject)));

    if (fileContext->WatchdogTimer != NULL) {
        WdfTimerStop(fileContext->WatchdogTimer, TRUE);
    }

    if (fileContext->SessionLock != NULL) {
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        if (fileContext->State != CtrlSessionStateClosed) {
            InterlockedExchange(&fileContext->State, CtrlSessionStateClosing);
        }
        WdfWaitLockRelease(fileContext->SessionLock);

        ControlTransportRuntimeBeginClose(fileContext);
        ControlSendSessionCleanup(fileContext);
        ControlSessionDrainInFlightIo(fileContext);
        ControlTransportRuntimeStop(fileContext);
        ControlSessionDrainPendingSlots(fileContext);

        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(fileContext);
        fileContext->SessionId = 0;
        fileContext->LastHeartbeatTick = 0;
        InterlockedExchange(&fileContext->State, CtrlSessionStateClosed);
        WdfWaitLockRelease(fileContext->SessionLock);
    }

    ControlSessionReleaseDeviceOpen(Context, FileObject);
}

NTSTATUS
ControlSessionHeartbeat(
    _In_ WDFFILEOBJECT FileObject,
    _Out_opt_ UINT64* SessionId
)
{
    NTSTATUS status;
    PCTRL_FILE_CONTEXT fileContext;

    fileContext = ControlGetFileContext(FileObject);
    if (fileContext->SessionLock == NULL) {
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(fileContext->SessionLock, NULL);
    status = ControlSessionEnterLocked(fileContext, SessionId);
    if (NT_SUCCESS(status)) {
        fileContext->LastHeartbeatTick = ControlSessionQueryTick();
        if (fileContext->WatchdogTimer != NULL) {
            WdfTimerStop(fileContext->WatchdogTimer, FALSE);
            WdfTimerStart(fileContext->WatchdogTimer, WDF_REL_TIMEOUT_IN_MS(CTRL_SESSION_WATCHDOG_TIMEOUT_MS));
        }
    }
    WdfWaitLockRelease(fileContext->SessionLock);
    return status;
}

NTSTATUS
ControlSessionAcquire(
    _In_ WDFFILEOBJECT FileObject,
    _Outptr_ PCTRL_FILE_CONTEXT* SessionContext,
    _Out_opt_ UINT64* SessionId
)
{
    NTSTATUS status;
    PCTRL_FILE_CONTEXT fileContext;

    *SessionContext = NULL;
    if (SessionId != NULL) {
        *SessionId = 0;
    }

    if (FileObject == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    fileContext = ControlGetFileContext(FileObject);
    if (fileContext->SessionLock == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    WdfWaitLockAcquire(fileContext->SessionLock, NULL);
    status = ControlSessionEnterLocked(fileContext, SessionId);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(fileContext->SessionLock);
        return status;
    }

    ControlSessionReferenceIo(fileContext);
    *SessionContext = fileContext;
    WdfWaitLockRelease(fileContext->SessionLock);
    return STATUS_SUCCESS;
}

VOID
ControlSessionRelease(
    _In_ PCTRL_FILE_CONTEXT SessionContext
)
{
    if (SessionContext == NULL) {
        return;
    }

    if (InterlockedDecrement(&SessionContext->InFlightRequestCount) == 0) {
        KeSetEvent(&SessionContext->InFlightZeroEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS
ControlSessionAcquireSlot(
    _In_ WDFFILEOBJECT FileObject,
    _Outptr_ PCTRL_FILE_CONTEXT* SessionContext,
    _Out_ UINT64* SessionId
)
{
    PCTRL_FILE_CONTEXT fileContext;
    CTRL_SESSION_STATE state;

    *SessionContext = NULL;
    *SessionId = 0;

    if (FileObject == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    fileContext = ControlGetFileContext(FileObject);
    if (fileContext->SessionLock == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    state = (CTRL_SESSION_STATE)InterlockedCompareExchange(&fileContext->State, 0, 0);
    if (state != CtrlSessionStateActive) {
        return ControlSessionMapStateStatus(state);
    }

    ControlSessionReferenceIo(fileContext);
    ControlSessionReferencePendingSlot(fileContext);

    state = (CTRL_SESSION_STATE)InterlockedCompareExchange(&fileContext->State, 0, 0);
    if (state != CtrlSessionStateActive ||
        fileContext->MiniportHandle == NULL ||
        fileContext->MiniportFileObject == NULL ||
        fileContext->MiniportDeviceObject == NULL ||
        fileContext->SessionId == 0 ||
        fileContext->TransportRuntime == NULL) {
        NTSTATUS status;

        status = ControlSessionMapStateStatus(state);
        if (NT_SUCCESS(status)) {
            status = STATUS_DEVICE_NOT_READY;
        }
        ControlSessionReleaseSlot(fileContext);
        return status;
    }

    *SessionId = fileContext->SessionId;
    *SessionContext = fileContext;
    return STATUS_SUCCESS;
}

VOID
ControlSessionReleaseSlot(
    _In_ PCTRL_FILE_CONTEXT SessionContext
)
{
    if (SessionContext == NULL) {
        return;
    }

    if (InterlockedDecrement(&SessionContext->PendingSlotCount) == 0) {
        KeSetEvent(&SessionContext->PendingSlotZeroEvent, IO_NO_INCREMENT, FALSE);
    }

    ControlSessionRelease(SessionContext);
}
