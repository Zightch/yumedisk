#include "read.h"

#include "..\internal.h"
#include "..\slot\slot.h"
#include "..\..\core\memory.h"

/* Clearing the signature before the object goes away is what makes a stale
   pointer visible to DiskCompleteReadRequest: a request that still looks valid
   when somebody settles it for the second time no longer carries its own
   signature. */
static
VOID
DiskFreeReadRequest(
    _In_ PYUME_READ_REQUEST Request
)
{
    Request->Signature = 0u;
    DiskFree(Request);
}

static
VOID
DiskFreeReadParentRequest(
    _In_ PYUME_READ_PARENT_REQUEST Parent
)
{
    Parent->Signature = 0u;
    DiskFree(Parent);
}

static
PYUME_READ_PARENT_REQUEST
DiskAllocReadParentRequest(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG TotalDataLength
)
{
    PYUME_READ_PARENT_REQUEST parent;

    parent = (PYUME_READ_PARENT_REQUEST)DiskAlloc(sizeof(*parent));
    if (parent == NULL) {
        return NULL;
    }

    RtlZeroMemory(parent, sizeof(*parent));
    parent->Srb = Srb;
    parent->TotalDataLength = TotalDataLength;
    parent->FinalStatus = STATUS_SUCCESS;
    parent->Signature = YUME_READ_PARENT_SIGNATURE;
    return parent;
}

static
PYUME_READ_REQUEST
DiskAllocReadRequest(
    _In_ PYUME_READ_PARENT_REQUEST Parent,
    _In_ UINT64 EventId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength,
    _In_ ULONG ByteOffset
)
{
    PYUME_READ_REQUEST request;

    request = (PYUME_READ_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return NULL;
    }

    RtlZeroMemory(request, sizeof(*request));
    request->Parent = Parent;
    request->EventId = EventId;
    request->Lba = Lba;
    request->BlockCount = BlockCount;
    request->DataLength = DataLength;
    request->ByteOffset = ByteOffset;
    request->Signature = YUME_READ_REQUEST_SIGNATURE;
    return request;
}

static
PYUME_READ_REQUEST
DiskFindNextPendingReadLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingReads.Flink;
         entry != &Queue->PendingReads;
         entry = entry->Flink) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (!request->SlotIssued) {
            return request;
        }
    }

    return NULL;
}

/* How many reads are still waiting for a slot. Reported with every completed
   batch so the app can tell "the batch filled" from "the queue is backed up
   past the batch size", which is what justifies growing it. */
static
ULONG
DiskCountUnissuedPendingLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;
    ULONG count;

    count = 0;
    for (entry = Queue->PendingReads.Flink;
         entry != &Queue->PendingReads;
         entry = entry->Flink) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (!request->SlotIssued) {
            count++;
        }
    }

    return count;
}

static
NTSTATUS
DiskQueryReadParentFinalStatus(
    _In_ PYUME_READ_PARENT_REQUEST Parent
)
{
    return (NTSTATUS)InterlockedCompareExchange(&Parent->FinalStatus, STATUS_SUCCESS, STATUS_SUCCESS);
}

static
VOID
DiskDetachPendingReadSiblingsLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue,
    _In_ PYUME_READ_PARENT_REQUEST Parent,
    _Inout_ PLIST_ENTRY DetachedRequests
)
{
    PLIST_ENTRY entry;

    entry = Queue->PendingReads.Flink;
    while (entry != &Queue->PendingReads) {
        PLIST_ENTRY nextEntry;
        PYUME_READ_REQUEST request;

        nextEntry = entry->Flink;
        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (request->Parent == Parent && !request->SlotIssued) {
            RemoveEntryList(&request->Link);
            Queue->PendingReadCount--;
            InsertTailList(DetachedRequests, &request->Link);
        }

        entry = nextEntry;
    }
}

static
PYUME_READ_REQUEST
DiskFindReadRequestByEventIdLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue,
    _In_ UINT64 EventId
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingReads.Flink;
         entry != &Queue->PendingReads;
         entry = entry->Flink) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_READ_REQUEST, Link);
        if (request->EventId == EventId) {
            return request;
        }
    }

    return NULL;
}

/* Settle one read fragment. Every path that finishes a fragment funnels
   through here, so this is where a fragment is allowed to be settled at most
   once: settling twice would decrement OutstandingFragmentCount twice and
   complete the same SRB twice, which reaches Storport as a controller error
   (disk Event 11, RaidUnitCompleteRequest bugcheck). An object that no longer
   carries its own signature has already been settled and freed, one whose
   Completed flag is already set is being settled for the second time. Both are
   counted and dropped instead of being passed on, so the path stays visible
   without taking the machine down. */
VOID
DiskCompleteReadRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_READ_REQUEST Request,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    PYUME_READ_PARENT_REQUEST parent;
    LONG remainingFragments;
    NTSTATUS finalStatus;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    parent = Request->Parent;

    if (Request->Signature != YUME_READ_REQUEST_SIGNATURE ||
        parent == NULL ||
        parent->Signature != YUME_READ_PARENT_SIGNATURE) {
        return;
    }

    if (InterlockedExchange(&Request->Completed, TRUE) != FALSE) {
        return;
    }

    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedCompareExchange(&parent->FinalStatus, Status, STATUS_SUCCESS);
    }

    remainingFragments = InterlockedDecrement(&parent->OutstandingFragmentCount);
    if (remainingFragments == 0) {
        if (parent->Signature != YUME_READ_PARENT_SIGNATURE) {
            DiskFreeReadRequest(Request);
            return;
        }

        if (InterlockedExchange(&parent->Completed, TRUE) != FALSE) {
            DiskFreeReadRequest(Request);
            return;
        }

        finalStatus = DiskQueryReadParentFinalStatus(parent);
        if (NT_SUCCESS(finalStatus)) {
            DiskCompleteScsiSrb(
                DeviceExtension,
                parent->Srb,
                STATUS_SUCCESS,
                parent->TotalDataLength);
        } else {
            DiskCompleteScsiSrb(DeviceExtension, parent->Srb, finalStatus, 0);
        }

        DiskFreeReadParentRequest(parent);
    }

    DiskFreeReadRequest(Request);
}

/* Pick the batch that takes the next read. Groups are served round robin, and
   within a group the head batch keeps taking reads until it is full. That
   combination is what holds two things at once:

   - A worker's reads are spread over the workers, not over the worker's own
     batches. Serving one batch from each group in turn keeps every worker's
     current batch filling at the rate its reads arrive, so a batch still reaches
     its full size instead of collecting two reads and waiting.
   - Within a group the head batch takes every read, and a partially filled
     batch is put back at the front of the list. The sibling batch a worker also
     has posted therefore stays empty until the head completes, which is exactly
     when the worker is busy copying the completed batch out: at that moment the
     sibling already has its slots in the pool and starts collecting the next
     reads without waiting for the worker to re-post.

   GroupId 0 means the batch was posted without a group; several such batches
   simply behave as a plain FIFO, head first. */
static
PYUME_READ_BATCH
DiskSelectReadBatchLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;
    PYUME_READ_BATCH selected;
    ULONG selectedGroup;

    selected = NULL;
    selectedGroup = MAXULONG;

    /* First pass: the lowest group after the one served last. Selection is by
       GroupId, so list order only breaks ties inside a group, where the first
       entry is that group's head batch. */
    for (entry = Queue->PostedReadBatches.Flink;
         entry != &Queue->PostedReadBatches;
         entry = entry->Flink) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(entry, YUME_READ_BATCH, Link);
        if (batch->GroupId <= Queue->LastReadGroup ||
            batch->GroupId >= selectedGroup) {
            continue;
        }
        selected = batch;
        selectedGroup = batch->GroupId;
    }

    if (selected != NULL) {
        return selected;
    }

    /* Nothing is posted after the last served group: wrap around to the lowest
       group so a worker that stayed busy for a while still gets its turn. */
    for (entry = Queue->PostedReadBatches.Flink;
         entry != &Queue->PostedReadBatches;
         entry = entry->Flink) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(entry, YUME_READ_BATCH, Link);
        if (batch->GroupId >= selectedGroup) {
            continue;
        }
        selected = batch;
        selectedGroup = batch->GroupId;
    }

    return selected;
}

/* Fill posted batches from pending reads. The head batch of a group keeps
   taking slots until it is full and completes; only then does the group's next
   batch start collecting. That matters when fewer reads are pending than the
   posted slots: spreading N reads over N batches leaves every one of them one
   slot short and nothing completes until a flush, while head-first finishes one
   real batch and starts filling the next. A batch completes exactly once, when
   its last slot is filled; a partially filled one waits for the app to flush or
   cancel it.

   The event is written while the queue lock is held: the batch is out of the
   list for that window, so a concurrent flush could otherwise complete the
   owner while the event bytes are still in flight. The record is 32 bytes in
   the request's non-paged output buffer, so no page fault can happen here. */
VOID
DiskDrainReadSlots(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];

    for (;;) {
        KIRQL oldIrql;
        PYUME_DISK_QUEUE_STATE queue;
        PYUME_READ_REQUEST request;
        PYUME_READ_BATCH batch;
        ULONG slotIndex;
        ULONG pendingAfter;
        BOOLEAN batchFull;

        pendingAfter = 0;
        batchFull = FALSE;
        queue = &disk->Queue;
        KeAcquireSpinLock(&queue->ReadQueueLock, &oldIrql);
        request = DiskFindNextPendingReadLocked(queue);
        if (request == NULL || IsListEmpty(&queue->PostedReadBatches)) {
            KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);
            break;
        }

        batch = DiskSelectReadBatchLocked(queue);
        RemoveEntryList(&batch->Link);
        queue->LastReadGroup = batch->GroupId;
        slotIndex = batch->NextSlot;
        batch->NextSlot++;
        request->SlotIssued = TRUE;

        if (!DiskWriteReadSlotEvent(
                (PYUMEDISK_READ_SLOT_EVENT)(ULONG_PTR)(
                    batch->ResultVa +
                    YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                    ((UINT64)slotIndex * sizeof(YUMEDISK_READ_SLOT_EVENT))),
                TargetId,
                request->EventId,
                request->Lba,
                request->BlockCount,
                request->DataLength)) {
            /* 应用缓冲在写事件时失效（直连端点上它是提交进程的用户地址）。
               这一格作废：读请求回到“还没发槽”，批已经摘在手上、没有别的
               路径能完成它，按缓冲错误收口，然后停止向这个 target 继续发槽
               ——同一个缓冲后面几格也会同样失败。 */
            request->SlotIssued = FALSE;
            batch->NextSlot--;
            KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);

            DiskCompleteSlot(
                DeviceExtension,
                &batch->Owner,
                STATUS_INVALID_USER_BUFFER);
            DiskFree(batch);
            break;
        }

        /* Whether this slot filled the batch is decided under the lock and
           carried out in a local: NextSlot is shared, and another drain that
           takes the last slot of the same batch would otherwise make this one
           believe it filled the batch too, completing and freeing it twice. */
        if (batch->NextSlot < batch->SlotCount) {
            /* Still this group's head: put it at the front so it also comes
               first in list order among its group's batches, which is what
               keeps the next read in this same batch. */
            InsertHeadList(&queue->PostedReadBatches, &batch->Link);
        } else {
            pendingAfter = DiskCountUnissuedPendingLocked(queue);
            batchFull = TRUE;
        }
        KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);

        if (batchFull) {
            PYUMEDISK_READ_BATCH_RESULT result;
            NTSTATUS resultStatus;

            /* 结果头也写在应用的输出缓冲里：直连端点上那是提交进程的用户
               地址，失效按缓冲错误完成，不让缺页进蓝屏。 */
            resultStatus = STATUS_SUCCESS;
            result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;
            __try {
                result->EventCount = batch->SlotCount;
                result->PendingReadCount = pendingAfter;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                resultStatus = STATUS_INVALID_USER_BUFFER;
            }
            DiskCompleteSlot(DeviceExtension, &batch->Owner, resultStatus);
            DiskFree(batch);
        }
    }
}

/* Complete every partially filled batch of the target. The app calls this when
   it has waited long enough for a batch to fill: strictly less than SlotCount
   events means the configured batch is larger than the real concurrency, and
   the app shrinks it from the count that comes back. Runs outside the queue
   lock because the owner completion calls into the KMDF.

   A batch with no event yet is left posted. It has nothing to report, and
   tearing it down would leave the target with fewer places to put an arriving
   read until its worker re-posts it, which at one slot per worker is most of
   the latency of a queue-depth-one load. */
VOID
DiskFlushReadBatches(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_DISK_QUEUE_STATE queue;
    LIST_ENTRY pending;
    LIST_ENTRY batches;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];
    queue = &disk->Queue;
    InitializeListHead(&pending);
    InitializeListHead(&batches);

    KeAcquireSpinLock(&queue->ReadQueueLock, &oldIrql);
    /* Take the posted list out first so the walk below cannot revisit the
       empty batches it puts back. Detach entry by entry on purpose: neither
       InsertTailList nor AppendTailList splices a list head correctly when the
       head is inserted as an entry, which leaves the target's list pointing at
       a stack frame and fault the next read that drains it. */
    while (!IsListEmpty(&queue->PostedReadBatches)) {
        InsertTailList(&pending, RemoveHeadList(&queue->PostedReadBatches));
    }
    while (!IsListEmpty(&pending)) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&pending), YUME_READ_BATCH, Link);
        if (batch->NextSlot == 0) {
            InsertTailList(&queue->PostedReadBatches, &batch->Link);
            continue;
        }
        InsertTailList(&batches, &batch->Link);
    }
    KeReleaseSpinLock(&queue->ReadQueueLock, oldIrql);

    while (!IsListEmpty(&batches)) {
        PYUME_READ_BATCH batch;
        PYUMEDISK_READ_BATCH_RESULT result;
        NTSTATUS resultStatus;

        batch = CONTAINING_RECORD(RemoveHeadList(&batches), YUME_READ_BATCH, Link);
        resultStatus = STATUS_SUCCESS;
        result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;
        __try {
            result->EventCount = batch->NextSlot;
            result->PendingReadCount = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resultStatus = STATUS_INVALID_USER_BUFFER;
        }
        DiskCompleteSlot(DeviceExtension, &batch->Owner, resultStatus);
        DiskFree(batch);
    }
}

/* 应用刚投递一副读批、驱动把排队读填进去之后调用。若此刻没有更多等待
   发槽的读，这副批已经不会再被填大：直接完成它，应用不必等到自己的冲刷
   窗口（10 ms 起）才收回结果。只收这一副：别的 worker 的批可能马上就有
   新读进来，统一冲刷会把它们一起提前收掉，高并发下批会越收越小。
   空批留在投递表里继续等读。只放在注册路径：读 SRB 到达路径如果也这样
   收，单笔到达会把每副批都立刻做成 1 格批，批化消失。 */
VOID
DiskCompleteIdleReadBatch(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId,
    _In_ UINT64 BatchId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_READ_BATCH found;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];
    found = NULL;

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    if (DiskCountUnissuedPendingLocked(&disk->Queue) == 0u) {
        for (entry = disk->Queue.PostedReadBatches.Flink;
             entry != &disk->Queue.PostedReadBatches;
             entry = entry->Flink) {
            PYUME_READ_BATCH batch;

            batch = CONTAINING_RECORD(entry, YUME_READ_BATCH, Link);
            if (batch->BatchId == BatchId) {
                found = batch;
                break;
            }
        }
        if ((found != NULL) && (found->NextSlot != 0u)) {
            RemoveEntryList(&found->Link);
        } else {
            found = NULL;
        }
    }
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    if (found != NULL) {
        PYUMEDISK_READ_BATCH_RESULT result;
        NTSTATUS resultStatus;

        resultStatus = STATUS_SUCCESS;
        result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)found->ResultVa;
        __try {
            result->EventCount = found->NextSlot | YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE;
            result->PendingReadCount = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resultStatus = STATUS_INVALID_USER_BUFFER;
        }
        DiskCompleteSlot(DeviceExtension, &found->Owner, resultStatus);
        DiskFree(found);
    }
}

NTSTATUS
DiskQueueReadSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_READ_PARENT_REQUEST parent;
    LIST_ENTRY stagedRequests;
    PYUME_READ_REQUEST request;
    ULONG splitBytes;
    ULONG fragmentCount;
    ULONG fragmentIndex;
    ULONG blockOffset;
    ULONG byteOffset;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    /* Ready 切到 Removing 在 InstanceLock 内完成；读入口在这里按状态统一
       拒绝，避免请求排进正在拆除的队列。 */
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    parent = DiskAllocReadParentRequest(Srb, DataLength);
    if (parent == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    splitBytes = disk->ReadSplitBytes;
    if (DataLength == 0u) {
        fragmentCount = 1u;
        splitBytes = 0u;
    } else {
        if (splitBytes == 0u || splitBytes > DataLength) {
            splitBytes = DataLength;
        }

        fragmentCount = (ULONG)((((UINT64)DataLength) + splitBytes - 1u) / splitBytes);
    }

    InitializeListHead(&stagedRequests);
    blockOffset = 0u;
    byteOffset = 0u;
    for (fragmentIndex = 0; fragmentIndex < fragmentCount; ++fragmentIndex) {
        UINT64 fragmentLba;
        ULONG fragmentBytes;
        ULONG fragmentBlockCount;

        if (DataLength == 0u) {
            fragmentLba = Lba;
            fragmentBytes = 0u;
            fragmentBlockCount = 0u;
        } else {
            ULONG remainingBytes;

            remainingBytes = DataLength - byteOffset;
            fragmentBytes = (remainingBytes < splitBytes) ? remainingBytes : splitBytes;
            fragmentBlockCount = fragmentBytes / disk->SectorSize;
            fragmentLba = Lba + blockOffset;
        }

        request = DiskAllocReadRequest(
            parent,
            DiskNextEventId(extension),
            fragmentLba,
            fragmentBlockCount,
            fragmentBytes,
            byteOffset);
        if (request == NULL) {
            while (!IsListEmpty(&stagedRequests)) {
                request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
                DiskFreeReadRequest(request);
            }

            DiskFreeReadParentRequest(parent);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        InsertTailList(&stagedRequests, &request->Link);
        blockOffset += fragmentBlockCount;
        byteOffset += fragmentBytes;
    }

    if (blockOffset != BlockCount) {
        while (!IsListEmpty(&stagedRequests)) {
            request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
            DiskFreeReadRequest(request);
        }

        DiskFreeReadParentRequest(parent);
        return STATUS_INVALID_PARAMETER;
    }

    parent->OutstandingFragmentCount = (LONG)fragmentCount;

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    /* target 可能在入口检查之后进入 Removing；在队列锁下复查，避免请求落进
       一次已经开始的拆除而永远等不到结算。 */
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);
        while (!IsListEmpty(&stagedRequests)) {
            request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
            DiskFreeReadRequest(request);
        }
        DiskFreeReadParentRequest(parent);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    while (!IsListEmpty(&stagedRequests)) {
        request = CONTAINING_RECORD(RemoveHeadList(&stagedRequests), YUME_READ_REQUEST, Link);
        InsertTailList(&disk->Queue.PendingReads, &request->Link);
    }
    disk->Queue.PendingReadCount += fragmentCount;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    DiskDrainReadSlots(DeviceExtension, TargetId);
    return STATUS_PENDING;
}

/* Settle one issued read: copy the payload into the owning SRB and finish the
   read with the ack status, taking down the sibling fragments of the same
   parent request when the ack reports an error. Returns STATUS_NOT_FOUND when
   no request matches the ack. */
NTSTATUS
DiskApplyReadAck(
    _In_ PVOID DeviceExtension,
    _In_ UINT32 TargetId,
    _In_ UINT64 EventId,
    _In_ NTSTATUS IoStatus,
    _In_ ULONG DataLength,
    _In_ UINT64 KernelVa
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_READ_REQUEST request;
    PYUME_READ_PARENT_REQUEST parent;
    LIST_ENTRY detachedRequests;
    KIRQL oldIrql;
    NTSTATUS commandStatus;
    NTSTATUS completionStatus;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    InitializeListHead(&detachedRequests);
    commandStatus = STATUS_SUCCESS;

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    request = DiskFindReadRequestByEventIdLocked(&disk->Queue, EventId);
    if (request == NULL) {
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);
        return STATUS_NOT_FOUND;
    }

    parent = request->Parent;
    RemoveEntryList(&request->Link);
    disk->Queue.PendingReadCount--;

    completionStatus = IoStatus;
    if (NT_SUCCESS(completionStatus)) {
        if (DataLength != request->DataLength) {
            completionStatus = STATUS_INVALID_PARAMETER;
            commandStatus = STATUS_INVALID_PARAMETER;
        } else if (DataLength != 0u && KernelVa == 0ull) {
            completionStatus = STATUS_INVALID_PARAMETER;
            commandStatus = STATUS_INVALID_PARAMETER;
        }
    }

    if (!NT_SUCCESS(completionStatus)) {
        (VOID)InterlockedCompareExchange(&parent->FinalStatus, completionStatus, STATUS_SUCCESS);
        DiskDetachPendingReadSiblingsLocked(&disk->Queue, parent, &detachedRequests);
    }
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    if (NT_SUCCESS(completionStatus)) {
        if (NT_SUCCESS(DiskQueryReadParentFinalStatus(parent)) &&
            DataLength != 0u) {
            /* KernelVa is the KMDF proxy's system mapping of the output
               buffer on the slot path, or the submitter's user address on the
               direct endpoint. Do not ProbeForRead it: kernel addresses are
               not user ranges and would be rejected. A stale mapping faults
               the copy; report that as a buffer error instead of letting the
               fault bugcheck the box. The parent status is set before this
               fragment is settled so the final SRB carries the failure. */
            __try {
                RtlCopyMemory(
                    (PUCHAR)parent->Srb->DataBuffer + request->ByteOffset,
                    (PVOID)(ULONG_PTR)KernelVa,
                    DataLength);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                completionStatus = STATUS_INVALID_USER_BUFFER;
                commandStatus = STATUS_INVALID_USER_BUFFER;
                (VOID)InterlockedCompareExchange(
                    &parent->FinalStatus,
                    completionStatus,
                    STATUS_SUCCESS);
            }
        }

    }

    DiskCompleteReadRequest(DeviceExtension, request, completionStatus);
    while (!IsListEmpty(&detachedRequests)) {
        PYUME_READ_REQUEST detachedRequest;

        detachedRequest =
            CONTAINING_RECORD(RemoveHeadList(&detachedRequests), YUME_READ_REQUEST, Link);
        DiskCompleteReadRequest(DeviceExtension, detachedRequest, completionStatus);
    }

    return commandStatus;
}
