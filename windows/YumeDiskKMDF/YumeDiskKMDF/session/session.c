#include "session.h"

#include "..\device\friendly_name.h"
#include "..\transport\runtime.h"
#include "..\transport\transport.h"
#include "close\fault.h"
#include "close\inject.h"

#define CTRL_SESSION_WATCHDOG_TIMEOUT_MS 10000u
/* Debug builds bound each close stage and turn a timeout or a non-zero owner
   count into a bugcheck with a snapshot. Release builds use
   CTRL_WAIT_INFINITE_MS instead: the close path waits until the owner account
   is settled, with no timeout, no abandon and no self-bugcheck. A genuine
   close bug therefore shows up as the documented hard hang. */
#define CTRL_SESSION_CLOSE_BUDGET_MS 5000u
#define CTRL_SESSION_CLOSE_VERIFY_MS 1000u
#if DBG
#define CTRL_SESSION_CLOSE_STAGE_TIMEOUT_MS CTRL_SESSION_CLOSE_VERIFY_MS
#else
#define CTRL_SESSION_CLOSE_STAGE_TIMEOUT_MS CTRL_WAIT_INFINITE_MS
#endif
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
        RtlZeroMemory(&FileContext->CloseFault, sizeof(FileContext->CloseFault));
#if DBG
        /* Read the fault-injection switch once per file object, before any slot
           is posted, so the test can observe a residual at close time. */
        FileContext->TestDropSlotRelease = ControlCloseTestDropSlotRelease();
#endif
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

/* 等到计数归零。TimeoutMs 是 debug 阶段的检测窗口；release 传
   CTRL_WAIT_INFINITE_MS，表示没有截止时间，等到 owner 结清为止。返回 FALSE
   只会在 debug 的真实超时发生；release 没有超时路径。 */
static
BOOLEAN
ControlSessionDrainCounter(
    _Inout_ volatile LONG* Counter,
    _Inout_ PKEVENT ZeroEvent,
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER timeout;
    PLARGE_INTEGER timeoutPtr;

    if (TimeoutMs == CTRL_WAIT_INFINITE_MS) {
        timeoutPtr = NULL;
    } else if (TimeoutMs == 0) {
        timeout.QuadPart = 0;
        timeoutPtr = &timeout;
    } else {
        timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000ll);
        timeoutPtr = &timeout;
    }

    while (InterlockedCompareExchange((volatile LONG*)Counter, 0, 0) != 0) {
        NTSTATUS waitStatus;

        waitStatus = KeWaitForSingleObject(
            ZeroEvent,
            Executive,
            KernelMode,
            FALSE,
            timeoutPtr);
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
    _In_ ULONG TimeoutMs
)
{
    return ControlSessionDrainCounter(
        &FileContext->InFlightRequestCount,
        &FileContext->InFlightZeroEvent,
        TimeoutMs);
}

static
BOOLEAN
ControlSessionDrainPendingSlots(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG TimeoutMs
)
{
    return ControlSessionDrainCounter(
        &FileContext->PendingSlotCount,
        &FileContext->PendingSlotZeroEvent,
        TimeoutMs);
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

/* 清扫命令可能因为 SCSI 的 target 生命周期栅栏被建盘或单盘移除占着而返回
   BUSY。BUSY 不改变任何状态，原样重发即可：debug 在关闭预算内重试，预算
   用完仍 BUSY 说明另一个生命周期入口卡住了，交给调用方记录故障快照；
   release 无限重试，不能把 BUSY 当成清扫成功继续拆句柄。 */
static
NTSTATUS
ControlSendSessionCleanup(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG TimeoutMs)
{
    LARGE_INTEGER delay;
    ULONGLONG deadline;
    ULONGLONG now;
    ULONG waitMs;
    NTSTATUS status;
    BOOLEAN infinite;

    infinite = (BOOLEAN)(TimeoutMs == CTRL_WAIT_INFINITE_MS);
    deadline = infinite ? 0ull :
        (KeQueryInterruptTime() + ((ULONGLONG)TimeoutMs * 10000ull));

    for (;;) {
        waitMs = CTRL_WAIT_INFINITE_MS;
        if (!infinite) {
            now = KeQueryInterruptTime();
            if (now < deadline) {
                waitMs = (ULONG)((deadline - now) / 10000ull);
                if (waitMs == 0u) {
                    waitMs = 1u;
                }
            } else {
                /* 预算已用完，再给它一次机会；BUSY 立即返回，不会挂住。 */
                waitMs = 1u;
            }
        }

        status = ControlSendSessionCleanupBounded(FileContext, waitMs);
        if (status != STATUS_DEVICE_BUSY) {
            return status;
        }

        if (!infinite && (KeQueryInterruptTime() >= deadline)) {
            return STATUS_DEVICE_BUSY;
        }

        delay.QuadPart = -((LONGLONG)10 * 10000ll);
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
}

/* 关闭的实际执行者。只有赢得选举的调用者进来；watchdog 和 EvtFileCleanup
   都使用这一条路径。debug 构建给每个阶段一个检测窗口，超时或计数不归零就
   留下快照并 bugcheck；release 构建没有任何超时和 abandon，等到 owner 结清
   才继续，清理真的卡死时关闭线程永久阻塞，表现为硬挂。 */
static
VOID
ControlSessionCloseOwner(
    _Inout_ PCTRL_FILE_CONTEXT FileContext,
    _In_ ULONG Source
)
{
    ULONG cleanupTimeout;
    ULONG verifyTimeout;
    NTSTATUS sendStatus;

    FileContext->CloseSource = Source;

#if DBG
    cleanupTimeout = CTRL_SESSION_CLOSE_BUDGET_MS;
    verifyTimeout = CTRL_SESSION_CLOSE_VERIFY_MS;
    {
        ULONG testTimeout;

        if (ControlCloseTestOverrideTimeout(&testTimeout)) {
            cleanupTimeout = testTimeout;
        }
        FileContext->TestDropSlotRelease = ControlCloseTestDropSlotRelease();
    }
#else
    cleanupTimeout = CTRL_WAIT_INFINITE_MS;
    verifyTimeout = CTRL_WAIT_INFINITE_MS;
#endif

    ControlTransportRuntimeBeginClose(FileContext);
    sendStatus = ControlSendSessionCleanup(FileContext, cleanupTimeout);
    if ((sendStatus == STATUS_TIMEOUT) || (sendStatus == STATUS_DEVICE_BUSY)) {
        ControlCloseFaultRecord(
            FileContext,
            CtrlCloseFaultTimeout,
            CtrlCloseStageCleanupSend,
            sendStatus,
            0);
    }

    if (!ControlSessionDrainInFlightIo(FileContext, verifyTimeout)) {
        ControlCloseFaultRecord(
            FileContext,
            CtrlCloseFaultResidual,
            CtrlCloseStageInFlightDrain,
            STATUS_TIMEOUT,
            0);
    }
    if (!ControlSessionDrainPendingSlots(FileContext, verifyTimeout)) {
        ControlCloseFaultRecord(
            FileContext,
            CtrlCloseFaultResidual,
            CtrlCloseStageSlotDrain,
            STATUS_TIMEOUT,
            0);
    }

    ControlTransportRuntimeStop(FileContext, verifyTimeout);
    ControlCloseMiniportHandle(FileContext, verifyTimeout);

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
#if DBG
    LARGE_INTEGER timeout;
#endif

    if (FileContext == NULL) {
        return;
    }

    previous = InterlockedCompareExchange(
        &FileContext->State,
        CtrlSessionStateClosing,
        CtrlSessionStateActive);
    if (previous == CtrlSessionStateClosing) {
        /* The owner is already closing. Debug waits one close budget and then
           returns; a real stall in the owner is reported by the owner's own
           stage check. Release waits until the owner signals completion. */
#if DBG
        timeout.QuadPart = -((LONGLONG)CTRL_SESSION_CLOSE_BUDGET_MS * 10000ll);
        (VOID)KeWaitForSingleObject(
            &FileContext->CloseDoneEvent,
            Executive,
            KernelMode,
            FALSE,
            &timeout);
#else
        (VOID)KeWaitForSingleObject(
            &FileContext->CloseDoneEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
#endif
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
        ControlCloseMiniportHandle(
            fileContext,
            CTRL_SESSION_CLOSE_STAGE_TIMEOUT_MS);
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
        (VOID)ControlTransportRuntimeStop(
            fileContext,
            CTRL_SESSION_CLOSE_STAGE_TIMEOUT_MS);
        WdfWaitLockAcquire(fileContext->SessionLock, NULL);
        ControlCloseMiniportHandle(
            fileContext,
            CTRL_SESSION_CLOSE_STAGE_TIMEOUT_MS);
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

#if DBG
    if (SessionContext->TestDropSlotRelease) {
        /* Debug fault injection: keep the owner counted so the close
           verification observes a residual instead of a clean drain. */
        return;
    }
#endif

    if (InterlockedDecrement(&SessionContext->PendingSlotCount) == 0) {
        KeSetEvent(&SessionContext->PendingSlotZeroEvent, IO_NO_INCREMENT, FALSE);
    }

    ControlSessionRelease(SessionContext);
}
