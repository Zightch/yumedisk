#include "lifecycle.h"

#include "..\\event\\event.h"
#include "..\\read\\read.h"
#include "..\\slot\\slot.h"
#include "..\\write\\write.h"
#include "..\\..\\core\\memory.h"

static
VOID
DiskResetQueueTargetState(
    _Inout_ PYUME_DISK Disk
)
{
    InitializeListHead(&Disk->Queue.PostedReadBatches);
    InitializeListHead(&Disk->Queue.PendingReads);
    InitializeListHead(&Disk->Queue.PostedWriteBatches);
    InitializeListHead(&Disk->Queue.PendingWrites);
    Disk->Queue.PostedReadSlotCount = 0;
    Disk->Queue.PendingReadCount = 0;
    Disk->Queue.PendingReadIssuedCount = 0;
    Disk->Queue.PostedWriteSlotCount = 0;
    Disk->Queue.PendingWriteCount = 0;
    Disk->Queue.WriteSlotPayloadBytes = 0;
    Disk->Queue.LastReadGroup = 0;
    Disk->EventSlot.PendingSrb = NULL;
    Disk->EventSlot.PendingToken = 0ull;
    Disk->EventSlot.PendingCompletionContext = 0ull;
    Disk->EventSlot.PendingCompletionRoutine = 0ull;
    Disk->EventSlot.SlotId = 0ull;
    Disk->EventSlot.KernelVa = 0ull;
    Disk->EventSlot.Capacity = 0u;
    Disk->EjectPending = 0;
    Disk->PendingStopEvent = 0;
    Disk->PendingStopEventStatus = 0;
    Disk->PendingTargetRemoved = 0;
    Disk->PendingTargetRemovedStatus = 0;
    Disk->AdoptAckStatus = STATUS_PENDING;
    Disk->StopAckWaiting = 0;
}

static
VOID
DiskCompleteTargetPendingInternal(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS IoStatus,
    _In_ NTSTATUS EventSlotStatus,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    LIST_ENTRY readRequests;
    LIST_ENTRY readBatches;
    LIST_ENTRY writeRequests;
    LIST_ENTRY writeBatches;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    InitializeListHead(&readRequests);
    InitializeListHead(&readBatches);
    InitializeListHead(&writeRequests);
    InitializeListHead(&writeBatches);

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingReads)) {
        readRequests = disk->Queue.PendingReads;
        readRequests.Blink->Flink = &readRequests;
        readRequests.Flink->Blink = &readRequests;
        InitializeListHead(&disk->Queue.PendingReads);
    }
    if (!IsListEmpty(&disk->Queue.PostedReadBatches)) {
        readBatches = disk->Queue.PostedReadBatches;
        readBatches.Blink->Flink = &readBatches;
        readBatches.Flink->Blink = &readBatches;
        InitializeListHead(&disk->Queue.PostedReadBatches);
    }
    disk->Queue.PendingReadCount = 0;
    disk->Queue.PendingReadIssuedCount = 0;
    disk->Queue.PostedReadSlotCount = 0;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingWrites)) {
        writeRequests = disk->Queue.PendingWrites;
        writeRequests.Blink->Flink = &writeRequests;
        writeRequests.Flink->Blink = &writeRequests;
        InitializeListHead(&disk->Queue.PendingWrites);
    }
    if (!IsListEmpty(&disk->Queue.PostedWriteBatches)) {
        writeBatches = disk->Queue.PostedWriteBatches;
        writeBatches.Blink->Flink = &writeBatches;
        writeBatches.Flink->Blink = &writeBatches;
        InitializeListHead(&disk->Queue.PostedWriteBatches);
    }
    disk->Queue.PendingWriteCount = 0;
    disk->Queue.PostedWriteSlotCount = 0;
    disk->Queue.WriteSlotPayloadBytes = 0;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    while (!IsListEmpty(&readRequests)) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&readRequests), YUME_READ_REQUEST, Link);
        DiskCompleteReadRequest(DeviceExtension, request, IoStatus);
    }

    while (!IsListEmpty(&readBatches)) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&readBatches), YUME_READ_BATCH, Link);
        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa)->EventCount =
            batch->NextSlot;
        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa)->PendingReadCount = 0;
        DiskCompleteSlot(DeviceExtension, &batch->Owner, IoStatus);
        DiskFree(batch);
    }

    while (!IsListEmpty(&writeRequests)) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&writeRequests), YUME_WRITE_REQUEST, Link);
        request->FinalStatus = IoStatus;
        DiskCompleteWriteRequest(DeviceExtension, request);
    }

    while (!IsListEmpty(&writeBatches)) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&writeBatches), YUME_WRITE_BATCH, Link);
        DiskCompleteWriteBatch(DeviceExtension, batch, batch->NextSlot, 0u, IoStatus);
    }

    /* 有事件记录时走 latch：没有挂起的 slot 也不会丢，等应用下一次投递。 */
    if (EventRecord != NULL) {
        DiskDeliverEventOrLatch(
            DeviceExtension,
            TargetId,
            EventRecord->EventKind,
            EventRecord->Status);
    } else {
        DiskCompletePendingEventSlot(DeviceExtension, TargetId, EventSlotStatus, NULL);
    }
}

VOID
DiskResetTargetQueueState(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    /* A target id can be reused right after RemoveDisk. Clearing the latches
       here keeps a late TargetRemoved for the previous instance from being
       delivered to the new disk. */
    DiskResetQueueTargetState(&extension->Disk[TargetId]);
}

VOID
DiskInitializeQueueState(
    _Out_ PDEVICE_CONTEXT Extension
)
{
    ULONG index;

    Extension->NextEventId = 0;

    for (index = 0; index < Extension->MaxTargets; ++index) {
        DiskResetQueueTargetState(&Extension->Disk[index]);
        KeInitializeEvent(
            &Extension->Disk[index].AdoptAckEvent,
            NotificationEvent,
            FALSE);
    }
}

VOID
DiskFreeQueuedState(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskResetQueueTargetState(&extension->Disk[index]);
    }
}

VOID
DiskCompleteTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Status
)
{
    DiskCompleteTargetPendingInternal(
        DeviceExtension,
        TargetId,
        Status,
        Status,
        NULL);
}

VOID
DiskCompleteTargetPendingWithEvent(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS IoStatus,
    _In_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    DiskCompleteTargetPendingInternal(
        DeviceExtension,
        TargetId,
        IoStatus,
        STATUS_SUCCESS,
        EventRecord);
}

VOID
DiskCompleteAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskCompleteTargetPending(DeviceExtension, index, Status);
    }
}

/* Flush worker: SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 要等该 target 已接收的
   写全部被应用 ack。HwStartIo 不能阻塞，所以请求排队，由常驻线程轮询
   PendingWriteCount 归零后完成 SRB。 */

#define YUME_FLUSH_TIMEOUT_MS 30000u
#define YUME_FLUSH_POLL_MS 1u
/* 弹出路径：在途写排空最多等 5 秒，交付 StopPending 后再等 3 秒接管 ack。
   两段预算分开计，最坏 8 秒；classpnp 会重试失败的 STOP，用户感知可能更长。 */
#define YUME_STOP_DRAIN_TIMEOUT_MS 5000u
#define YUME_STOP_ACK_TIMEOUT_MS 3000u

static
BOOLEAN
DiskTargetDrainedToWatermark(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    BOOLEAN drained;

    if (TargetId >= Extension->MaxTargets) {
        return TRUE;
    }

    /* 只等编号不大于水位的写：水位之后到达的写属于下一次 flush，不能把它
       算进本次排空，否则持续写入会让 SYNCHRONIZE CACHE 永远等下去。 */
    drained = TRUE;
    KeAcquireSpinLock(&Extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
    for (entry = Extension->Disk[TargetId].Queue.PendingWrites.Flink;
         entry != &Extension->Disk[TargetId].Queue.PendingWrites;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
        if (request->EventId <= WatermarkEventId) {
            drained = FALSE;
            break;
        }
    }
    KeReleaseSpinLock(&Extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);
    return drained;
}

static
BOOLEAN
DiskFlushTargetDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    ULONG index;

    if (TargetId != YUME_FLUSH_ALL_TARGETS) {
        return DiskTargetDrainedToWatermark(Extension, TargetId, WatermarkEventId);
    }

    for (index = 0; index < Extension->MaxTargets; ++index) {
        if (!DiskTargetDrainedToWatermark(Extension, index, WatermarkEventId)) {
            return FALSE;
        }
    }

    return TRUE;
}

static
BOOLEAN
DiskWaitFlushDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId,
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER interval;
    ULONG waitedMs;

    interval.QuadPart = -(LONGLONG)YUME_FLUSH_POLL_MS * 10000;
    waitedMs = 0;
    while (!DiskFlushTargetDrained(Extension, TargetId, WatermarkEventId)) {
        if (InterlockedCompareExchange(&Extension->FlushStop, 1, 1) == 1) {
            return FALSE;
        }
        if (waitedMs >= TimeoutMs) {
            return FALSE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        waitedMs += YUME_FLUSH_POLL_MS;
    }

    return TRUE;
}

/* 弹出 SRB 的第二段等待：先在途写排空（DiskWaitFlushDrained），
   再交付 StopPending 让应用把 staging 接管到自己的缓冲，等它回
   AdoptStagingAck。3 秒内没有 ack 或 ack 报错都按弹出失败处理：
   撤掉还没交付的事件，设备保留，应用状态不变。 */
static
BOOLEAN
DiskWaitStopAck(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId
)
{
    LARGE_INTEGER timeout;
    NTSTATUS status;
    BOOLEAN accepted;
    PYUME_DISK disk;

    if (TargetId >= Extension->MaxTargets) {
        return FALSE;
    }

    disk = &Extension->Disk[TargetId];
    KeClearEvent(&disk->AdoptAckEvent);
    disk->AdoptAckStatus = STATUS_PENDING;
    InterlockedExchange(&disk->StopAckWaiting, 1);

    DiskDeliverEventOrLatch(
        Extension,
        TargetId,
        YumeDiskDiskEventStopPending,
        STATUS_SUCCESS);

    timeout.QuadPart = -(LONGLONG)YUME_STOP_ACK_TIMEOUT_MS * 10000;
    status = KeWaitForSingleObject(
        &disk->AdoptAckEvent,
        Executive,
        KernelMode,
        FALSE,
        &timeout);
    InterlockedExchange(&disk->StopAckWaiting, 0);

    accepted = status == STATUS_SUCCESS && disk->AdoptAckStatus == STATUS_SUCCESS;
    if (!accepted) {
        /* 应用可能已经把记录移出 staging；驱动按失败处理，事件不能再补发。 */
        DiskDiscardStopEvent(Extension, TargetId);
    }
    return accepted;
}

static
VOID
DiskCompleteFlushRequest(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_FLUSH_REQUEST Request,
    _In_ BOOLEAN Success
)
{
    PSTORAGE_REQUEST_BLOCK srb;

    srb = (PSTORAGE_REQUEST_BLOCK)Request->Srb;
    if (srb != NULL) {
        srb->SrbStatus = Success ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
        StorPortNotification(RequestComplete, Extension, srb);
    }

    /* 弹出等待结束（成功或失败）后重新接受写：失败时设备保留，成功时系统
       随后移除 unit，由移除路径继续拒绝。 */
    if (Request->Stop && Request->TargetId < Extension->MaxTargets) {
        InterlockedExchange(&Extension->Disk[Request->TargetId].EjectPending, 0);
    }
}

static
VOID
DiskCancelFlushRequests(
    _In_ PDEVICE_CONTEXT Extension
)
{
    LIST_ENTRY local;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    InitializeListHead(&local);
    KeAcquireSpinLock(&Extension->FlushLock, &oldIrql);
    while (!IsListEmpty(&Extension->FlushList)) {
        entry = RemoveHeadList(&Extension->FlushList);
        InsertTailList(&local, entry);
    }
    KeReleaseSpinLock(&Extension->FlushLock, oldIrql);

    while (!IsListEmpty(&local)) {
        PYUME_FLUSH_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&local), YUME_FLUSH_REQUEST, Link);
        DiskCompleteFlushRequest(Extension, request, FALSE);
        DiskFree(request);
    }
}

static
VOID
DiskFlushThread(
    _In_ PVOID Context
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)Context;
    for (;;) {
        LIST_ENTRY local;
        BOOLEAN empty;
        KIRQL oldIrql;

        KeWaitForSingleObject(&extension->FlushEvent, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&extension->FlushStop, 1, 1) == 1) {
            break;
        }

        InitializeListHead(&local);
        KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
        while (!IsListEmpty(&extension->FlushList)) {
            InsertTailList(&local, RemoveHeadList(&extension->FlushList));
        }
        empty = IsListEmpty(&extension->FlushList);
        if (empty) {
            KeResetEvent(&extension->FlushEvent);
        }
        KeReleaseSpinLock(&extension->FlushLock, oldIrql);

        while (!IsListEmpty(&local)) {
            PYUME_FLUSH_REQUEST request;
            BOOLEAN drained;

            request = CONTAINING_RECORD(RemoveHeadList(&local), YUME_FLUSH_REQUEST, Link);
            drained = DiskWaitFlushDrained(
                extension,
                request->TargetId,
                request->WatermarkEventId,
                request->TimeoutMs);
            if (drained && request->Stop) {
                drained = DiskWaitStopAck(extension, request->TargetId);
            }
            DiskCompleteFlushRequest(extension, request, drained);
            DiskFree(request);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID
DiskInitializeFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    NTSTATUS status;

    KeInitializeSpinLock(&Extension->FlushLock);
    InitializeListHead(&Extension->FlushList);
    KeInitializeEvent(&Extension->FlushEvent, NotificationEvent, FALSE);
    Extension->FlushStop = 0;
    Extension->FlushThreadHandle = NULL;
    Extension->FlushThreadObject = NULL;

    status = PsCreateSystemThread(
        &Extension->FlushThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DiskFlushThread,
        Extension);
    if (!NT_SUCCESS(status)) {
        Extension->FlushThreadHandle = NULL;
        return;
    }

    (VOID)ObReferenceObjectByHandle(
        Extension->FlushThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        KernelMode,
        &Extension->FlushThreadObject,
        NULL);
}

VOID
DiskShutdownFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    InterlockedExchange(&Extension->FlushStop, 1);
    KeSetEvent(&Extension->FlushEvent, IO_NO_INCREMENT, FALSE);

    if (Extension->FlushThreadObject != NULL) {
        KeWaitForSingleObject(
            Extension->FlushThreadObject,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        ObDereferenceObject(Extension->FlushThreadObject);
        Extension->FlushThreadObject = NULL;
    }

    if (Extension->FlushThreadHandle != NULL) {
        ZwClose(Extension->FlushThreadHandle);
        Extension->FlushThreadHandle = NULL;
    }

    DiskCancelFlushRequests(Extension);
}

/* START STOP UNIT(LoEj=1)：排进同一个 worker，先等排空再等接管 ack。 */
BOOLEAN
DiskQueueAdoptEjectSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_FLUSH_REQUEST request;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (extension->FlushThreadHandle == NULL ||
        TargetId >= extension->MaxTargets) {
        return FALSE;
    }

    request = (PYUME_FLUSH_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return FALSE;
    }
    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->TimeoutMs = YUME_STOP_DRAIN_TIMEOUT_MS;
    request->Stop = TRUE;
    /* 在写队列锁内置位并取水位：已入队的写 EventId 都不大于水位，之后
       到达的写在 DiskQueueWriteSrb 的同一把锁下看到 EjectPending 而被拒绝。 */
    KeAcquireSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
    InterlockedExchange(&extension->Disk[TargetId].EjectPending, 1);
    request->WatermarkEventId =
        (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
    KeReleaseSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

BOOLEAN
DiskQueueFlushSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_FLUSH_REQUEST request;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (extension->FlushThreadHandle == NULL) {
        return FALSE;
    }

    request = (PYUME_FLUSH_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return FALSE;
    }
    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->TimeoutMs = YUME_FLUSH_TIMEOUT_MS;
    if (TargetId != YUME_FLUSH_ALL_TARGETS && TargetId < extension->MaxTargets) {
        /* 单 target flush：在写队列锁下取水位，已入队的写都落在水位之前。 */
        KeAcquireSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
        request->WatermarkEventId =
            (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
        KeReleaseSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);
    } else {
        request->WatermarkEventId =
            (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
    }

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}
