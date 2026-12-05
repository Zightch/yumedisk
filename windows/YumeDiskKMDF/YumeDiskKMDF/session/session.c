#include "session.h"

#include "..\device\friendly_name.h"
#include "..\transport\runtime.h"
#include "..\transport\transport.h"

#define CTRL_SESSION_WATCHDOG_TIMEOUT_MS 10000u

/* 关闭在所有构建里都等 owner 结清：没有超时、没有 abandon、没有自触发
   bugcheck。debug 与 release 的行为一致，清理真的卡死时关闭线程永久阻塞，
   表现为文档化的硬挂。 */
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

/* 等到计数归零。没有截止时间：等到 owner 结清为止。 */
static
VOID
ControlSessionDrainCounter(
    _Inout_ volatile LONG* Counter,
    _Inout_ PKEVENT ZeroEvent
)
{
    while (InterlockedCompareExchange((volatile LONG*)Counter, 0, 0) != 0) {
        (VOID)KeWaitForSingleObject(
            ZeroEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
    }
}

static
VOID
ControlSessionDrainInFlightIo(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    ControlSessionDrainCounter(
        &FileContext->InFlightRequestCount,
        &FileContext->InFlightZeroEvent);
}

static
VOID
ControlSessionDrainPendingSlots(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    ControlSessionDrainCounter(
        &FileContext->PendingSlotCount,
        &FileContext->PendingSlotZeroEvent);
}

/* 关闭的实际执行者。只有赢得选举的调用者进来；watchdog 和 EvtFileCleanup
   都使用这一条路径，所有构建都等 owner 结清，没有超时和 abandon，清理真的
   卡死时关闭线程永久阻塞，表现为硬挂。 */
static
VOID
ControlSessionCloseOwner(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    ControlTransportRuntimeBeginClose(FileContext);
    /* 清扫只发一次：BUSY 不再是 SCSI 清扫的结果，重试条件不存在。关闭链按
       no-return 契约没有失败出口，清扫的失败结果不能被改写成第二条关闭语义。 */
    (VOID)ControlSendSessionCleanup(FileContext);

    ControlSessionDrainInFlightIo(FileContext);
    ControlSessionDrainPendingSlots(FileContext);

    ControlTransportRuntimeStop(FileContext);
    /* detach 的状态已经由 ControlCloseMiniportHandle 返回；关闭链没有失败
       出口，这里按契约丢弃。它不会再把端点字段清零当成成功来继续。 */
    (VOID)ControlCloseMiniportHandle(FileContext);

    FileContext->SessionId = 0;
    FileContext->LastHeartbeatTick = 0;
}

/* 关闭入口。Active → Closing 的 CAS 决定唯一的 owner；后到的入口在
   CloseDoneEvent 上等到 owner 的确定完成。所有构建都无限等待，owner 的故障
   路径自己阻塞，所以后到者不可能先返回。 */
VOID
ControlSessionClose(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    LONG previous;

    if (FileContext == NULL) {
        return;
    }

    previous = InterlockedCompareExchange(
        &FileContext->State,
        CtrlSessionStateClosing,
        CtrlSessionStateActive);
    if (previous == CtrlSessionStateClosing) {
        /* The owner is already closing: wait for its definite completion. */
        (VOID)KeWaitForSingleObject(
            &FileContext->CloseDoneEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        return;
    }
    if (previous == CtrlSessionStateClosed) {
        return;
    }
    if (previous != CtrlSessionStateActive) {
        /* Session never became active: take the close ownership directly. */
        InterlockedExchange(&FileContext->State, CtrlSessionStateClosing);
    }

    ControlSessionCloseOwner(FileContext);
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

    /* watchdog 既是活性检测者，也是关闭执行者。它必须执行：另一条入口是
       file cleanup，而一个进程活着但心跳已死时 cleanup 可能永远不来，会话的
       磁盘和 miniport 资源仍要回收。关闭链的失败表现是无结果契约——等不到
       owner 结清就永久阻塞，没有第二条“只发起不执行”的路径。 */
    ControlSessionClose(fileContext);

    WdfTimerStop(Timer, FALSE);
}

/* 打开失败现场的收尾。走到这里时这个 file context 从来没有进入过 Active：
   SessionId 为 0、端点没挂、watchdog 没启动，此刻没有任何其他线程能访问到它。

   因此这里不取 SessionLock。保护一个没有读者的临界区只会把失败路径变成挂死：
   ControlCloseMiniportHandle 等的是 miniport 应答，持着锁等它会让之后所有
   需要这把锁的路径（心跳、清理、关闭选举）一起停住，而它们等的对象根本还没
   建立起来。 */
static
NTSTATUS
ControlSessionAbandonOpen(
    _Inout_ PCTRL_FILE_CONTEXT FileContext
)
{
    NTSTATUS detachStatus;

    detachStatus = ControlCloseMiniportHandle(FileContext);
    FileContext->SessionId = 0;
    FileContext->LastHeartbeatTick = 0;
    InterlockedExchange(&FileContext->State, CtrlSessionStateInvalid);
    return detachStatus;
}

NTSTATUS
ControlSessionTryOpen(
    _In_ WDFFILEOBJECT FileObject,
    _Out_opt_ UINT64* SessionId
)
{
    NTSTATUS status;
    NTSTATUS teardownStatus;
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

    status = ControlSessionCreateResources(fileContext, FileObject);
    if (!NT_SUCCESS(status)) {
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return status;
    }

    status = ControlOpenMiniportHandle(&handle, &fileObject, &deviceObject);
    if (!NT_SUCCESS(status)) {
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
        teardownStatus = ControlSessionAbandonOpen(fileContext);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        /* The open failed; the teardown is part of the same definite result. If
           detaching the endpoint also failed, report that instead of pretending
           the device was returned to a clean state. */
        return NT_SUCCESS(teardownStatus) ? status : teardownStatus;
    }

    /* Slots do not run without the direct endpoint, so a failed attach is a
       failed session rather than a session on the slow path. */
    status = ControlAttachMiniportEndpoint(fileContext);
    if (!NT_SUCCESS(status)) {
        (VOID)ControlTransportRuntimeStop(fileContext);
        teardownStatus = ControlSessionAbandonOpen(fileContext);
        if (SessionId != NULL) {
            *SessionId = 0;
        }
        return NT_SUCCESS(teardownStatus) ? status : teardownStatus;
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
        ControlSessionClose(fileContext);
    }

    /* 回收边界：这里（以及 watchdog）只回收会话——miniport 端点、runtime 和
       target。设备打开归属属于 app 的 file object，由框架的独占打开在句柄
       关闭、file object 删除时释放；本驱动没有任何路径把归属从活着的 file
       object 转走，所以 watchdog 关闭会话后，设备要等该进程关闭句柄才可重开。 */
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
