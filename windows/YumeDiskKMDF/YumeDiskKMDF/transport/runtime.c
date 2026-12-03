#include "runtime.h"

#include "slot/slot.h"
#include "..\core\memory.h"

#define CTRL_TRANSPORT_SLOT_POOL_HARD_LIMIT 1024
#define CTRL_TRANSPORT_SYNC_POOL_HARD_LIMIT 256

NTSYSAPI
NTSTATUS
NTAPI
ZwCreateEvent(
    _Out_ PHANDLE EventHandle,
    _In_ ACCESS_MASK DesiredAccess,
    _In_opt_ POBJECT_ATTRIBUTES ObjectAttributes,
    _In_ EVENT_TYPE EventType,
    _In_ BOOLEAN InitialState
);

NTSYSAPI
NTSTATUS
NTAPI
ZwResetEvent(
    _In_ HANDLE EventHandle,
    _Out_opt_ PLONG PreviousState
);

typedef enum _CTRL_TRANSPORT_RUNTIME_STATE {
    CtrlTransportRuntimeStopped = 0,
    CtrlTransportRuntimeRunning = 1,
    CtrlTransportRuntimeClosing = 2
} CTRL_TRANSPORT_RUNTIME_STATE;

struct _CTRL_TRANSPORT_RUNTIME {
    PCTRL_FILE_CONTEXT SessionContext;
    WDFSPINLOCK FreeListLock;
    WDFSPINLOCK SyncFreeListLock;
    WDFSPINLOCK ActiveListLock;
    LIST_ENTRY FreeList;
    LIST_ENTRY SyncFreeList;
    LIST_ENTRY ActiveList;
    KEVENT ActiveZeroEvent;
    volatile LONG State;
    volatile LONG ActiveCount;
    volatile LONG PoolObjectCount;
    volatile LONG PoolHighWater;
    volatile LONG PoolAcquireFailures;
    volatile LONG SyncPoolObjectCount;
    volatile LONG SyncPoolHighWater;
    volatile LONG SyncPoolAcquireFailures;
    volatile LONG64 TokenSeed;
};

static
VOID
ControlTransportRuntimeReferenceActive(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    if (InterlockedIncrement(&Runtime->ActiveCount) == 1) {
        KeClearEvent(&Runtime->ActiveZeroEvent);
    }
}

static
VOID
ControlTransportRuntimeDereferenceActive(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    if (InterlockedDecrement(&Runtime->ActiveCount) == 0) {
        KeSetEvent(&Runtime->ActiveZeroEvent, IO_NO_INCREMENT, FALSE);
    }
}

static
VOID
ControlTransportRuntimeUpdateHighWater(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime,
    _In_ LONG Value
)
{
    LONG oldValue;

    oldValue = InterlockedCompareExchange(&Runtime->PoolHighWater, 0, 0);
    while (Value > oldValue) {
        LONG previousValue;

        previousValue = InterlockedCompareExchange(&Runtime->PoolHighWater, Value, oldValue);
        if (previousValue == oldValue) {
            break;
        }
        oldValue = previousValue;
    }
}

static
VOID
ControlTransportRuntimeUpdateSyncHighWater(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime,
    _In_ LONG Value
)
{
    LONG oldValue;

    oldValue = InterlockedCompareExchange(&Runtime->SyncPoolHighWater, 0, 0);
    while (Value > oldValue) {
        LONG previousValue;

        previousValue = InterlockedCompareExchange(&Runtime->SyncPoolHighWater, Value, oldValue);
        if (previousValue == oldValue) {
            break;
        }
        oldValue = previousValue;
    }
}

static
VOID
ControlTransportRuntimeResetSlotRequest(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    SlotRequest->SessionContext = NULL;
    SlotRequest->Request = NULL;
    SlotRequest->Command = YumeDiskCommandInvalid;
    SlotRequest->SlotId = 0;
    SlotRequest->TargetId = 0;
    SlotRequest->SlotType = YumeDiskSlotTypeInvalid;
    SlotRequest->DirectBuffer = NULL;
    SlotRequest->DirectBufferSize = 0;
    SlotRequest->ActiveListed = FALSE;
    SlotRequest->CompletionState = 0;
    SlotRequest->CompletionStatus = STATUS_UNSUCCESSFUL;
    SlotRequest->ActiveToken = 0;

    if (SlotRequest->MessageBuffer != NULL && SlotRequest->MessageBufferSize != 0) {
        RtlZeroMemory(SlotRequest->MessageBuffer, SlotRequest->MessageBufferSize);
    }
}

static
VOID
ControlTransportRuntimeDestroySlotRequest(
    _Inout_opt_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    if (SlotRequest == NULL) {
        return;
    }

    ControlFree(SlotRequest->MessageBuffer);
    SlotRequest->MessageBuffer = NULL;
    ControlFree(SlotRequest);
}

static
VOID
ControlTransportRuntimeClearPendingEventSlot(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    PCTRL_FILE_CONTEXT sessionContext;

    if (SlotRequest == NULL ||
        SlotRequest->Command != YumeDiskCommandSubmitEventSlot ||
        SlotRequest->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return;
    }

    sessionContext = SlotRequest->SessionContext;
    if (sessionContext == NULL || sessionContext->PendingEventSlotLock == NULL) {
        return;
    }

    WdfSpinLockAcquire(sessionContext->PendingEventSlotLock);
    if (sessionContext->PendingEventSlots[SlotRequest->TargetId] == SlotRequest) {
        sessionContext->PendingEventSlots[SlotRequest->TargetId] = NULL;
    }
    WdfSpinLockRelease(sessionContext->PendingEventSlotLock);
}

static
VOID
ControlTransportRuntimeDestroySyncCommandBuffer(
    _Inout_opt_ PCTRL_SYNC_COMMAND_BUFFER CommandBuffer
)
{
    if (CommandBuffer == NULL) {
        return;
    }

    if (CommandBuffer->EventHandle != NULL) {
        ZwClose(CommandBuffer->EventHandle);
        CommandBuffer->EventHandle = NULL;
    }
    ControlFree(CommandBuffer->IoctlBuffer);
    CommandBuffer->IoctlBuffer = NULL;
    ControlFree(CommandBuffer);
}

static
NTSTATUS
ControlTransportRuntimeCreateSyncCommandBuffer(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime,
    _In_ ULONG IoctlBufferSize,
    _Outptr_ PCTRL_SYNC_COMMAND_BUFFER* CommandBuffer
)
{
    OBJECT_ATTRIBUTES eventAttributes;
    PCTRL_SYNC_COMMAND_BUFFER commandBuffer;
    NTSTATUS status;

    *CommandBuffer = NULL;

    commandBuffer = (PCTRL_SYNC_COMMAND_BUFFER)ControlAlloc(sizeof(*commandBuffer));
    if (commandBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(commandBuffer, sizeof(*commandBuffer));
    InitializeListHead(&commandBuffer->PoolLink);
    commandBuffer->Runtime = Runtime;

    commandBuffer->IoctlBuffer = (PUCHAR)ControlAlloc(IoctlBufferSize);
    if (commandBuffer->IoctlBuffer == NULL) {
        ControlTransportRuntimeDestroySyncCommandBuffer(commandBuffer);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    commandBuffer->IoctlBufferSize = IoctlBufferSize;

    InitializeObjectAttributes(
        &eventAttributes,
        NULL,
        OBJ_KERNEL_HANDLE,
        NULL,
        NULL);
    status = ZwCreateEvent(
        &commandBuffer->EventHandle,
        SYNCHRONIZE | EVENT_MODIFY_STATE,
        &eventAttributes,
        NotificationEvent,
        FALSE);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeDestroySyncCommandBuffer(commandBuffer);
        return status;
    }

    *CommandBuffer = commandBuffer;
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlTransportRuntimeCreateSlotRequest(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime,
    _In_ ULONG MessageBufferSize,
    _Outptr_ PCTRL_ASYNC_SLOT_REQUEST* SlotRequest
)
{
    PCTRL_ASYNC_SLOT_REQUEST slotRequest;

    *SlotRequest = NULL;

    slotRequest = (PCTRL_ASYNC_SLOT_REQUEST)ControlAlloc(sizeof(*slotRequest));
    if (slotRequest == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(slotRequest, sizeof(*slotRequest));
    InitializeListHead(&slotRequest->PoolLink);
    slotRequest->Runtime = Runtime;

    slotRequest->MessageBuffer = (PUCHAR)ControlAlloc(MessageBufferSize);
    if (slotRequest->MessageBuffer == NULL) {
        ControlTransportRuntimeDestroySlotRequest(slotRequest);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    slotRequest->MessageBufferSize = MessageBufferSize;

    ControlTransportRuntimeResetSlotRequest(slotRequest);
    *SlotRequest = slotRequest;
    return STATUS_SUCCESS;
}

static
VOID
ControlTransportRuntimeFreeSlotPool(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    for (;;) {
        PLIST_ENTRY entry;
        PCTRL_ASYNC_SLOT_REQUEST slotRequest;

        WdfSpinLockAcquire(Runtime->FreeListLock);
        if (IsListEmpty(&Runtime->FreeList)) {
            WdfSpinLockRelease(Runtime->FreeListLock);
            break;
        }
        entry = RemoveHeadList(&Runtime->FreeList);
        WdfSpinLockRelease(Runtime->FreeListLock);

        slotRequest = CONTAINING_RECORD(entry, CTRL_ASYNC_SLOT_REQUEST, PoolLink);
        ControlTransportRuntimeDestroySlotRequest(slotRequest);
    }
}

static
VOID
ControlTransportRuntimeFreeSyncCommandPool(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    for (;;) {
        PLIST_ENTRY entry;
        PCTRL_SYNC_COMMAND_BUFFER commandBuffer;

        WdfSpinLockAcquire(Runtime->SyncFreeListLock);
        if (IsListEmpty(&Runtime->SyncFreeList)) {
            WdfSpinLockRelease(Runtime->SyncFreeListLock);
            break;
        }
        entry = RemoveHeadList(&Runtime->SyncFreeList);
        WdfSpinLockRelease(Runtime->SyncFreeListLock);

        commandBuffer = CONTAINING_RECORD(entry, CTRL_SYNC_COMMAND_BUFFER, PoolLink);
        ControlTransportRuntimeDestroySyncCommandBuffer(commandBuffer);
    }
}

static
VOID
ControlTransportRuntimeDeleteLocks(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    if (Runtime->SyncFreeListLock != NULL) {
        WdfObjectDelete(Runtime->SyncFreeListLock);
        Runtime->SyncFreeListLock = NULL;
    }

    if (Runtime->ActiveListLock != NULL) {
        WdfObjectDelete(Runtime->ActiveListLock);
        Runtime->ActiveListLock = NULL;
    }

    if (Runtime->FreeListLock != NULL) {
        WdfObjectDelete(Runtime->FreeListLock);
        Runtime->FreeListLock = NULL;
    }
}

/* 等待活动请求归零，最多等 TimeoutMs。ActiveZeroEvent 是通知事件，计数只在
   关闭开始后单调下降，所以一次有界等待就足以判断。 */
static
BOOLEAN
ControlTransportRuntimeDrainActive(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime,
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;

    if (InterlockedCompareExchange(&Runtime->ActiveCount, 0, 0) == 0) {
        return TRUE;
    }

    if (TimeoutMs == 0) {
        timeout.QuadPart = 0;
    } else {
        timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000ll);
    }
    waitStatus = KeWaitForSingleObject(
        &Runtime->ActiveZeroEvent,
        Executive,
        KernelMode,
        FALSE,
        &timeout);
    if (waitStatus == STATUS_TIMEOUT &&
        InterlockedCompareExchange(&Runtime->ActiveCount, 0, 0) != 0) {
        return FALSE;
    }

    return TRUE;
}

/* 关闭预算用完后，把活动表里的 slot 交给 abandon 收尾。已经交给 miniport 的
   请求只清 token、保持 pending，让输出缓冲随 IRP 继续有效；对象不还回池，
   runtime 内存也不释放：miniport 可能仍持有 owner 指针。 */
static
VOID
ControlTransportRuntimeAbandonActive(
    _Inout_ PCTRL_TRANSPORT_RUNTIME Runtime
)
{
    LIST_ENTRY local;
    PLIST_ENTRY entry;

    InitializeListHead(&local);
    WdfSpinLockAcquire(Runtime->ActiveListLock);
    entry = Runtime->ActiveList.Flink;
    while (entry != &Runtime->ActiveList) {
        PLIST_ENTRY next;
        PCTRL_ASYNC_SLOT_REQUEST slotRequest;

        next = entry->Flink;
        slotRequest = CONTAINING_RECORD(entry, CTRL_ASYNC_SLOT_REQUEST, PoolLink);
        RemoveEntryList(entry);
        /* 与正常释放共享 ActiveListed：双方都只在把节点移出活动表后清标志，
           竞争的一方看到 FALSE 就不会再移除同一个节点。 */
        slotRequest->ActiveListed = FALSE;
        InsertTailList(&local, entry);
        entry = next;
    }
    WdfSpinLockRelease(Runtime->ActiveListLock);

    while (!IsListEmpty(&local)) {
        PCTRL_ASYNC_SLOT_REQUEST slotRequest;

        entry = RemoveHeadList(&local);
        slotRequest = CONTAINING_RECORD(entry, CTRL_ASYNC_SLOT_REQUEST, PoolLink);
        ControlAbandonAsyncSlotRequest(slotRequest);
    }
}

NTSTATUS
ControlTransportRuntimeStart(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFFILEOBJECT FileObject
)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    PCTRL_TRANSPORT_RUNTIME runtime;
    NTSTATUS status;

    if (Context == NULL || FileObject == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Context->TransportRuntime != NULL) {
        return STATUS_DEVICE_BUSY;
    }

    runtime = (PCTRL_TRANSPORT_RUNTIME)ControlAlloc(sizeof(*runtime));
    if (runtime == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(runtime, sizeof(*runtime));
    runtime->SessionContext = Context;
    runtime->State = CtrlTransportRuntimeRunning;
    runtime->ActiveCount = 0;
    InitializeListHead(&runtime->FreeList);
    InitializeListHead(&runtime->SyncFreeList);
    InitializeListHead(&runtime->ActiveList);
    KeInitializeEvent(&runtime->ActiveZeroEvent, NotificationEvent, TRUE);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfSpinLockCreate(&attributes, &runtime->FreeListLock);
    if (!NT_SUCCESS(status)) {
        ControlFree(runtime);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfSpinLockCreate(&attributes, &runtime->SyncFreeListLock);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeDeleteLocks(runtime);
        ControlFree(runtime);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = FileObject;
    status = WdfSpinLockCreate(&attributes, &runtime->ActiveListLock);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeDeleteLocks(runtime);
        ControlFree(runtime);
        return status;
    }

    if (InterlockedCompareExchangePointer((PVOID volatile*)&Context->TransportRuntime, runtime, NULL) != NULL) {
        ControlTransportRuntimeDeleteLocks(runtime);
        ControlFree(runtime);
        return STATUS_DEVICE_BUSY;
    }

    return STATUS_SUCCESS;
}

VOID
ControlTransportRuntimeBeginClose(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (Context == NULL) {
        return;
    }

    runtime = Context->TransportRuntime;
    if (runtime == NULL) {
        return;
    }

    InterlockedExchange(&runtime->State, CtrlTransportRuntimeClosing);
}

BOOLEAN
ControlTransportRuntimeStop(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (Context == NULL) {
        return TRUE;
    }

    runtime = (PCTRL_TRANSPORT_RUNTIME)InterlockedExchangePointer(
        (PVOID volatile*)&Context->TransportRuntime,
        NULL);
    if (runtime == NULL) {
        return TRUE;
    }

    InterlockedExchange(&runtime->State, CtrlTransportRuntimeClosing);
    if (!ControlTransportRuntimeDrainActive(runtime, TimeoutMs)) {
        /* 剩余预算不足以等完活动请求：abandon 它们并保留 runtime 内存。已经
           交给 miniport 的请求连同 IRP 一起保留，见 ControlAbandonAsyncSlotRequest。
           这些对象由系统重启回收，不随 file object 结束。 */
        DbgPrintEx(
            DPFLTR_IHVDRIVER_ID,
            DPFLTR_ERROR_LEVEL,
            "YumeDiskKMDF: runtime stop timed out, active=%ld\n",
            InterlockedCompareExchange(&runtime->ActiveCount, 0, 0));
        InterlockedExchange(&runtime->State, CtrlTransportRuntimeStopped);
        ControlTransportRuntimeAbandonActive(runtime);
        return FALSE;
    }

    InterlockedExchange(&runtime->State, CtrlTransportRuntimeStopped);
    ControlTransportRuntimeFreeSlotPool(runtime);
    ControlTransportRuntimeFreeSyncCommandPool(runtime);
    ControlTransportRuntimeDeleteLocks(runtime);
    ControlFree(runtime);
    return TRUE;
}

/* 关闭预算用完后使用：abandon 活动表里的 slot，然后把 runtime 指针置空。
   不释放池、锁和 runtime 本身：miniport 可能仍持有 owner 指针，这些内存
   由系统重启回收。已交给 miniport 的请求保持 pending，输出缓冲随 IRP
   一起有界泄漏。 */
VOID
ControlTransportRuntimeAbandon(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (Context == NULL) {
        return;
    }

    runtime = (PCTRL_TRANSPORT_RUNTIME)InterlockedExchangePointer(
        (PVOID volatile*)&Context->TransportRuntime,
        NULL);
    if (runtime == NULL) {
        return;
    }

    InterlockedExchange(&runtime->State, CtrlTransportRuntimeStopped);
    ControlTransportRuntimeAbandonActive(runtime);
}

NTSTATUS
ControlTransportRuntimeAcquireSlotRequest(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG MessageBufferSize,
    _Outptr_ PCTRL_ASYNC_SLOT_REQUEST* SlotRequest
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;
    PCTRL_ASYNC_SLOT_REQUEST slotRequest;
    NTSTATUS status;
    LONG createdCount;

    *SlotRequest = NULL;

    if (Context == NULL || MessageBufferSize == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    runtime = Context->TransportRuntime;
    if (runtime == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (InterlockedCompareExchange(&runtime->State, 0, 0) != CtrlTransportRuntimeRunning) {
        InterlockedIncrement(&runtime->PoolAcquireFailures);
        return STATUS_DELETE_PENDING;
    }

    ControlTransportRuntimeReferenceActive(runtime);
    if (InterlockedCompareExchange(&runtime->State, 0, 0) != CtrlTransportRuntimeRunning) {
        ControlTransportRuntimeDereferenceActive(runtime);
        InterlockedIncrement(&runtime->PoolAcquireFailures);
        return STATUS_DELETE_PENDING;
    }

    slotRequest = NULL;
    WdfSpinLockAcquire(runtime->FreeListLock);
    if (!IsListEmpty(&runtime->FreeList)) {
        PLIST_ENTRY entry;

        entry = RemoveHeadList(&runtime->FreeList);
        slotRequest = CONTAINING_RECORD(entry, CTRL_ASYNC_SLOT_REQUEST, PoolLink);
    }
    WdfSpinLockRelease(runtime->FreeListLock);

    if (slotRequest == NULL) {
        createdCount = InterlockedIncrement(&runtime->PoolObjectCount);
        if (createdCount > CTRL_TRANSPORT_SLOT_POOL_HARD_LIMIT) {
            InterlockedDecrement(&runtime->PoolObjectCount);
            ControlTransportRuntimeDereferenceActive(runtime);
            InterlockedIncrement(&runtime->PoolAcquireFailures);
            return STATUS_DEVICE_BUSY;
        }

        status = ControlTransportRuntimeCreateSlotRequest(
            runtime,
            MessageBufferSize,
            &slotRequest);
        if (!NT_SUCCESS(status)) {
            InterlockedDecrement(&runtime->PoolObjectCount);
            ControlTransportRuntimeDereferenceActive(runtime);
            InterlockedIncrement(&runtime->PoolAcquireFailures);
            return status;
        }

        ControlTransportRuntimeUpdateHighWater(runtime, createdCount);
    } else if (slotRequest->MessageBufferSize < MessageBufferSize) {
        ControlTransportRuntimeReleaseSlotRequest(slotRequest);
        InterlockedIncrement(&runtime->PoolAcquireFailures);
        return STATUS_BUFFER_TOO_SMALL;
    }

    ControlTransportRuntimeResetSlotRequest(slotRequest);
    slotRequest->SessionContext = Context;
    WdfSpinLockAcquire(runtime->ActiveListLock);
    InsertTailList(&runtime->ActiveList, &slotRequest->PoolLink);
    slotRequest->ActiveListed = TRUE;
    WdfSpinLockRelease(runtime->ActiveListLock);
    *SlotRequest = slotRequest;
    return STATUS_SUCCESS;
}

VOID
ControlTransportRuntimeReleaseSlotRequest(
    _Inout_opt_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;
    BOOLEAN activeListed;

    if (SlotRequest == NULL) {
        return;
    }

    runtime = SlotRequest->Runtime;
    if (runtime == NULL) {
        ControlTransportRuntimeDestroySlotRequest(SlotRequest);
        return;
    }

    ControlTransportRuntimeClearPendingEventSlot(SlotRequest);

    /* ActiveListed 只在活动表锁内变化。abandon 路径可能在释放线程之前把节点
       移到自己的本地表并清掉标志；这时释放方既不能再次移除节点，也不能把
       节点插进池表，否则会同时改写两条链。 */
    WdfSpinLockAcquire(runtime->ActiveListLock);
    activeListed = SlotRequest->ActiveListed;
    if (activeListed) {
        RemoveEntryList(&SlotRequest->PoolLink);
        SlotRequest->ActiveListed = FALSE;
    }
    WdfSpinLockRelease(runtime->ActiveListLock);

    ControlTransportRuntimeResetSlotRequest(SlotRequest);

    if (activeListed) {
        WdfSpinLockAcquire(runtime->FreeListLock);
        InsertTailList(&runtime->FreeList, &SlotRequest->PoolLink);
        WdfSpinLockRelease(runtime->FreeListLock);
    }

    ControlTransportRuntimeDereferenceActive(runtime);
}

UINT64
ControlTransportRuntimeNextToken(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (Context == NULL) {
        return 0ull;
    }

    /* A caller only reaches here holding an active reference taken by
       ControlTransportRuntimeAcquireSlotRequest, so the runtime outlives it. */
    runtime = Context->TransportRuntime;
    if (runtime == NULL) {
        return 0ull;
    }

    return (UINT64)InterlockedIncrement64(&runtime->TokenSeed);
}

NTSTATUS
ControlTransportRuntimeAcquireSyncCommandBuffer(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG IoctlBufferSize,
    _Outptr_ PCTRL_SYNC_COMMAND_BUFFER* CommandBuffer
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;
    PCTRL_SYNC_COMMAND_BUFFER commandBuffer;
    NTSTATUS status;
    LONG createdCount;

    *CommandBuffer = NULL;

    if (Context == NULL || IoctlBufferSize == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    runtime = Context->TransportRuntime;
    if (runtime == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (InterlockedCompareExchange(&runtime->State, 0, 0) != CtrlTransportRuntimeRunning) {
        InterlockedIncrement(&runtime->SyncPoolAcquireFailures);
        return STATUS_DELETE_PENDING;
    }

    ControlTransportRuntimeReferenceActive(runtime);
    if (InterlockedCompareExchange(&runtime->State, 0, 0) != CtrlTransportRuntimeRunning) {
        ControlTransportRuntimeDereferenceActive(runtime);
        InterlockedIncrement(&runtime->SyncPoolAcquireFailures);
        return STATUS_DELETE_PENDING;
    }

    commandBuffer = NULL;
    WdfSpinLockAcquire(runtime->SyncFreeListLock);
    if (!IsListEmpty(&runtime->SyncFreeList)) {
        PLIST_ENTRY entry;

        entry = RemoveHeadList(&runtime->SyncFreeList);
        commandBuffer = CONTAINING_RECORD(entry, CTRL_SYNC_COMMAND_BUFFER, PoolLink);
    }
    WdfSpinLockRelease(runtime->SyncFreeListLock);

    if (commandBuffer == NULL) {
        createdCount = InterlockedIncrement(&runtime->SyncPoolObjectCount);
        if (createdCount > CTRL_TRANSPORT_SYNC_POOL_HARD_LIMIT) {
            InterlockedDecrement(&runtime->SyncPoolObjectCount);
            ControlTransportRuntimeDereferenceActive(runtime);
            InterlockedIncrement(&runtime->SyncPoolAcquireFailures);
            return STATUS_DEVICE_BUSY;
        }

        status = ControlTransportRuntimeCreateSyncCommandBuffer(
            runtime,
            IoctlBufferSize,
            &commandBuffer);
        if (!NT_SUCCESS(status)) {
            InterlockedDecrement(&runtime->SyncPoolObjectCount);
            ControlTransportRuntimeDereferenceActive(runtime);
            InterlockedIncrement(&runtime->SyncPoolAcquireFailures);
            return status;
        }

        ControlTransportRuntimeUpdateSyncHighWater(runtime, createdCount);
    } else if (commandBuffer->IoctlBufferSize < IoctlBufferSize) {
        ControlTransportRuntimeDestroySyncCommandBuffer(commandBuffer);
        commandBuffer = NULL;

        status = ControlTransportRuntimeCreateSyncCommandBuffer(
            runtime,
            IoctlBufferSize,
            &commandBuffer);
        if (!NT_SUCCESS(status)) {
            InterlockedDecrement(&runtime->SyncPoolObjectCount);
            ControlTransportRuntimeDereferenceActive(runtime);
            InterlockedIncrement(&runtime->SyncPoolAcquireFailures);
            return status;
        }
    }

    RtlZeroMemory(commandBuffer->IoctlBuffer, commandBuffer->IoctlBufferSize);
    RtlZeroMemory(&commandBuffer->IoStatus, sizeof(commandBuffer->IoStatus));
    (VOID)ZwResetEvent(commandBuffer->EventHandle, NULL);
    *CommandBuffer = commandBuffer;
    return STATUS_SUCCESS;
}

VOID
ControlTransportRuntimeReleaseSyncCommandBuffer(
    _Inout_opt_ PCTRL_SYNC_COMMAND_BUFFER CommandBuffer
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (CommandBuffer == NULL) {
        return;
    }

    runtime = CommandBuffer->Runtime;
    if (runtime == NULL) {
        ControlTransportRuntimeDestroySyncCommandBuffer(CommandBuffer);
        return;
    }

    WdfSpinLockAcquire(runtime->SyncFreeListLock);
    InsertTailList(&runtime->SyncFreeList, &CommandBuffer->PoolLink);
    WdfSpinLockRelease(runtime->SyncFreeListLock);

    ControlTransportRuntimeDereferenceActive(runtime);
}

VOID
ControlTransportRuntimeAbandonSyncCommandBuffer(
    _Inout_opt_ PCTRL_SYNC_COMMAND_BUFFER CommandBuffer
)
{
    PCTRL_TRANSPORT_RUNTIME runtime;

    if (CommandBuffer == NULL) {
        return;
    }

    /* IoctlBuffer 与这个对象本身都不释放也不回池：挂起的 IRP 完成时还会写入
       IoctlBuffer 和对象里的 IoStatus。事件对象由 IRP 自己持有引用，关闭句柄
       不会提前回收。泄漏是有界的：只有超时路径会走到这里，每个对象只泄漏一次。 */
    if (CommandBuffer->EventHandle != NULL) {
        ZwClose(CommandBuffer->EventHandle);
        CommandBuffer->EventHandle = NULL;
    }
    CommandBuffer->IoctlBuffer = NULL;

    runtime = CommandBuffer->Runtime;
    CommandBuffer->Runtime = NULL;
    if (runtime != NULL) {
        ControlTransportRuntimeDereferenceActive(runtime);
    }
    /* 故意不 ControlFree(CommandBuffer)：IRP 完成时写入 CommandBuffer->IoStatus。 */
}
