#include "session.h"

#include "..\device\friendly_name.h"
#include "..\transport\runtime.h"
#include "..\transport\transport.h"

#define CTRL_SESSION_WATCHDOG_TIMEOUT_MS 10000u
/* 一次关闭的总预算。实际入口只有 watchdog 和 EvtFileCleanup 两处；owner 在
   清理消息、in-flight 计数、pending slot、runtime 和 detach 各阶段使用剩余
   预算，预算用完直接 abandon。后到的关闭入口在 CloseDoneEvent 上等待，等待
   使用自己的关闭预算。 */
#define CTRL_SESSION_CLOSE_BUDGET_MS 5000u
#define CTRL_SESSION_CLOSE_NORMAL 0u
#define CTRL_SESSION_CLOSE_WATCHDOG 1u

#define CTRL_SESSION_CLOSING_STATUS STATUS_DELETE_PENDING

EVT_WDF_TIMER ControlEvtSessionWatchdogTimer;

static
LONGLONG
ControlSessionNow(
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
    return ((UINT64)ControlSessionNow()) ^ (UINT64)(ULONG_PTR)PsGetCurrentProcessId();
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
        KeInitializeEvent(&FileContext->CloseDoneEvent, NotificationEvent, FALSE);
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
ControlSessionTryEnter(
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
LONGLONG
ControlSessionRemainingMs(
    _In_ LONGLONG Deadline
)
{
    LONGLONG remaining;

    remaining = Deadline - ControlSessionNow();
    if (remaining <= 0) {
        return 0;
    }
    return remaining / 10000;
}

/* 等到计数归零或关闭预算用完。超时返回 FALSE，调用方走强制收尾。 */
static
BOOLEAN
ControlSessionDrainCounter(
    _Inout_ volatile LONG* Counter,
    _Inout_ PKEVENT ZeroEvent,
    _In_ LONGLONG Deadline
)
{
    while (InterlockedCompareExchange((volatile LONG*)Counter, 0, 0) != 0) {
        LARGE_INTEGER timeout;
        LONGLONG remainingMs;
        NTSTATUS waitStatus;

        remainingMs = ControlSessionRemainingMs(Deadline);
        if (remainingMs == 0) {
            return FALSE;
        }
        timeout.QuadPart = -(remainingMs * 10000);
        waitStatus = KeWaitForSingleObject(
            ZeroEvent,
            Executive,
            KernelMode,
            FALSE,
            &timeout);
        if (waitStatus == STATUS_TIMEOUT &&
            InterlockedCompareExchange((volatile LONG*)Counter, 0, 0) != 0) {
            return FALSE;
        }
    }

    return TRUE;
}

static
BOOLEAN
ControlSessionDrainInFlightIo(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ LONGLONG Deadline
)
{
    return ControlSessionDrainCounter(
        &FileContext->InFlightRequestCount,
        &FileContext->InFlightZeroEvent,
        Deadline);
}

static
BOOLEAN
ControlSessionDrainPendingSlots(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ LONGLONG Deadline
)
{
    return ControlSessionDrainCounter(
        &FileContext->PendingSlotCount,
        &FileContext->PendingSlotZeroEvent,
        Deadline);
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

/* 关闭的实际执行者。只有赢得选举的调用者进来；watchdog 和 EvtFileCleanup
   都使用这一条路径，正常退出只是计数已经归零、不进入强制分支。 */
static
VOID
ControlSessionCloseOwner(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG Source
)
{
    LONGLONG deadline;
    BOOLEAN drained;
    NTSTATUS sendStatus;

    deadline = ControlSessionNow() + ((LONGLONG)CTRL_SESSION_CLOSE_BUDGET_MS * 10000ll);
    drained = TRUE;

    ControlTransportRuntimeBeginClose(FileContext);
    sendStatus = ControlSendSessionCleanupBounded(
        FileContext,
        (ULONG)ControlSessionRemainingMs(deadline));

    if (sendStatus == STATUS_TIMEOUT) {
        /* 关闭消息没有回来：不再尝试 detach，直接走 abandon。 */
        drained = FALSE;
    } else {
        if (!ControlSessionDrainInFlightIo(FileContext, deadline)) {
            drained = FALSE;
        }
        if (!ControlSessionDrainPendingSlots(FileContext, deadline)) {
            drained = FALSE;
        }
    }

    if (drained &&
        ControlTransportRuntimeStop(
            FileContext,
            (ULONG)ControlSessionRemainingMs(deadline))) {
        ControlCloseMiniportHandle(
            FileContext,
            (ULONG)ControlSessionRemainingMs(deadline));
    } else {
        /* 预算用完：完成活动表里的 slot。stop 超时时已经由它完成并置空
           runtime 指针，这里的 Abandon 只会处理仍未排空的 runtime。池对象
           不释放，由文件对象结束回收；这里只保证进程能继续退出。 */
        DbgPrintEx(
            DPFLTR_IHVDRIVER_ID,
            DPFLTR_ERROR_LEVEL,
            "YumeDiskKMDF: session close %lu timed out, inFlight=%ld pendingSlot=%ld\n",
            Source,
            InterlockedCompareExchange(&FileContext->InFlightRequestCount, 0, 0),
            InterlockedCompareExchange(&FileContext->PendingSlotCount, 0, 0));
        ControlTransportRuntimeAbandon(FileContext);
        /* 关闭消息或 detach 的 IRP 可能还挂着：不能关 miniport 句柄或解引用
           文件对象，否则删除会等 IRP 完成。只丢引用，保证当前线程返回。 */
        ControlAbandonMiniportHandle(FileContext);
    }

    FileContext->SessionId = 0;
    FileContext->LastHeartbeatTick = 0;
}

/* 关闭入口。Active → Closing 的 CAS 决定唯一的 owner；后到的入口在
   CloseDoneEvent 上等待，等待使用自己的关闭预算，超时后直接返回，不再复制
   一套关闭流程。 */
VOID
ControlSessionClose(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG Source
)
{
    LONG previous;
    LARGE_INTEGER timeout;

    if (FileContext == NULL) {
        return;
    }

    previous = InterlockedCompareExchange(
        &FileContext->State,
        CtrlSessionStateClosing,
        CtrlSessionStateActive);
    if (previous == CtrlSessionStateClosing) {
        timeout.QuadPart = -((LONGLONG)CTRL_SESSION_CLOSE_BUDGET_MS * 10000ll);
        (VOID)KeWaitForSingleObject(
            &FileContext->CloseDoneEvent,
            Executive,
            KernelMode,
            FALSE,
            &timeout);
        return;
    }
    if (previous == CtrlSessionStateClosed) {
        return;
    }
    if (previous != CtrlSessionStateActive) {
        /* Session never became active: take the close ownership directly. */
        InterlockedExchange(&FileContext->State, CtrlSessionStateClosing);
    }

    ControlSessionCloseOwner(FileContext, Source);
    InterlockedExchange(&FileContext->State, CtrlSessionStateClosed);
    KeSetEvent(&FileContext->CloseDoneEvent, IO_NO_INCREMENT, FALSE);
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

    nowTick = ControlSessionNow();
    elapsedTick = nowTick - fileContext->LastHeartbeatTick;
    if (elapsedTick < ((LONGLONG)CTRL_SESSION_WATCHDOG_TIMEOUT_MS * 10000ll)) {
        WdfWaitLockRelease(fileContext->SessionLock);
        return;
    }

    WdfWaitLockRelease(fileContext->SessionLock);

    ControlSessionClose(fileContext, CTRL_SESSION_CLOSE_WATCHDOG);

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
    fileContext->LastHeartbeatTick = ControlSessionNow();
    InterlockedExchange(&fileContext->State, CtrlSessionStateInvalid);
    WdfWaitLockRelease(fileContext->SessionLock);

    status = ControlTransportRuntimeStart(fileContext, FileObject);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(fileContext, CTRL_SESSION_CLOSE_BUDGET_MS);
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
        (VOID)ControlTransportRuntimeStop(fileContext, CTRL_SESSION_CLOSE_BUDGET_MS);
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(fileContext, CTRL_SESSION_CLOSE_BUDGET_MS);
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
        /* 不等待正在运行的回调：它可能正持有同一把关闭权。清理参与下面的
           选举，等的是 CloseDoneEvent 而不是定时器本身。 */
        WdfTimerStop(fileContext->WatchdogTimer, FALSE);
    }

    if (fileContext->SessionLock != NULL) {
        ControlSessionClose(fileContext, CTRL_SESSION_CLOSE_NORMAL);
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
    status = ControlSessionTryEnter(fileContext, SessionId);
    if (NT_SUCCESS(status)) {
        fileContext->LastHeartbeatTick = ControlSessionNow();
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
    status = ControlSessionTryEnter(fileContext, SessionId);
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
