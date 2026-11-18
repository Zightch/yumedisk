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
    InitializeListHead(&Disk->Queue.PostedWriteSlots);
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
    Disk->EventSlot.Flags = 0u;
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
    LIST_ENTRY writeSlots;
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
    InitializeListHead(&writeSlots);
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
    if (!IsListEmpty(&disk->Queue.PostedWriteSlots)) {
        writeSlots = disk->Queue.PostedWriteSlots;
        writeSlots.Blink->Flink = &writeSlots;
        writeSlots.Flink->Blink = &writeSlots;
        InitializeListHead(&disk->Queue.PostedWriteSlots);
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

    while (!IsListEmpty(&writeSlots)) {
        PYUME_POSTED_SLOT slot;

        slot = CONTAINING_RECORD(RemoveHeadList(&writeSlots), YUME_POSTED_SLOT, Link);
        DiskCompleteSlot(DeviceExtension, &slot->Owner, IoStatus);
        DiskFree(slot);
    }

    DiskCompletePendingEventSlot(DeviceExtension, TargetId, EventSlotStatus, EventRecord);
}

VOID
DiskInitializeQueueState(
    _Out_ PDEVICE_CONTEXT Extension
)
{
    ULONG index;

    Extension->NextEventId = 0;
    Extension->DebugProgressCounter = 0;
    Extension->DebugReadCompletionsRejected = 0;
    Extension->DebugReadDuplicated = 0;
    Extension->DebugWriteCompletionsRejected = 0;
    Extension->DebugWriteDuplicated = 0;
    Extension->DebugReadRequestsQueued = 0;
    Extension->DebugReadSlotsIssued = 0;
    Extension->DebugReadAcksApplied = 0;
    Extension->DebugReadRequestsCompleted = 0;
    Extension->DebugReadRequestsFailed = 0;
    Extension->DebugWriteRequestsQueued = 0;
    Extension->DebugWriteFragmentsIssued = 0;
    Extension->DebugWriteAcksApplied = 0;
    Extension->DebugWriteRequestsCompleted = 0;
    Extension->DebugWriteRequestsFailed = 0;
    Extension->DebugReadAckTicks = 0;
    Extension->DebugReadAckSamples = 0;
    Extension->DebugReadRegisterTicks = 0;
    Extension->DebugReadRegisterSamples = 0;

    for (index = 0; index < Extension->MaxTargets; ++index) {
        DiskResetQueueTargetState(&Extension->Disk[index]);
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

VOID
DiskCompleteTargetPendingIo(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Status
)
{
    DiskCompleteTargetPending(DeviceExtension, TargetId, Status);
}

VOID
DiskCompleteAllPendingIo(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
)
{
    DiskCompleteAllPending(DeviceExtension, Status);
}

/* Flush worker: SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 要等该 target 已接收的
   写全部被应用 ack。HwStartIo 不能阻塞，所以请求排队，由常驻线程轮询
   PendingWriteCount 归零后完成 SRB。 */

#define YUME_FLUSH_TIMEOUT_MS 30000u
#define YUME_FLUSH_POLL_MS 1u

static
ULONG
DiskReadPendingWriteCount(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId
)
{
    KIRQL oldIrql;
    ULONG count;

    if (TargetId >= Extension->MaxTargets) {
        return 0;
    }

    KeAcquireSpinLock(&Extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
    count = Extension->Disk[TargetId].Queue.PendingWriteCount;
    KeReleaseSpinLock(&Extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);
    return count;
}

static
BOOLEAN
DiskFlushTargetDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId
)
{
    ULONG index;

    if (TargetId != YUME_FLUSH_ALL_TARGETS) {
        return DiskReadPendingWriteCount(Extension, TargetId) == 0;
    }

    for (index = 0; index < Extension->MaxTargets; ++index) {
        if (DiskReadPendingWriteCount(Extension, index) != 0) {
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
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER interval;
    ULONG waitedMs;

    interval.QuadPart = -(LONGLONG)YUME_FLUSH_POLL_MS * 10000;
    waitedMs = 0;
    while (!DiskFlushTargetDrained(Extension, TargetId)) {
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
            drained = DiskWaitFlushDrained(extension, request->TargetId, request->TimeoutMs);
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

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}
