#include "write.h"

#include "..\internal.h"
#include "..\slot\slot.h"
#include "..\..\core\memory.h"

/* 临时测量：借用读路径的调试计数位，统计 SRB 进来到写槽填好（含完成回调）
   的整段耗时，见 docs/tmp/todo-memory-disk-io-latency.md。 */
static
UINT64
DiskWriteProbeTicks(
    VOID
)
{
    return (UINT64)KeQueryPerformanceCounter(NULL).QuadPart;
}

static
ULONG
DiskBitmapWordCount(
    _In_ ULONG BitCount
)
{
    return (BitCount + (sizeof(ULONG) * 8u) - 1u) / (sizeof(ULONG) * 8u);
}

static
NTSTATUS
DiskSettleWriteAckRange(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ const YUMEDISK_WRITE_ACK_RANGE* Range,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
);

static
PYUME_WRITE_REQUEST
DiskAllocWriteRequest(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UINT64 EventId,
    _In_ UINT64 Lba,
    _In_ ULONG BlockCount,
    _In_ ULONG DataLength,
    _In_ ULONG SectorSize
)
{
    PYUME_WRITE_REQUEST request;
    ULONG maxSeq;
    ULONG bitmapWordCount;
    SIZE_T allocationSize;

    if (SectorSize == 0 || DataLength == 0 || (DataLength % SectorSize) != 0) {
        return NULL;
    }

    maxSeq = DataLength / SectorSize;
    bitmapWordCount = DiskBitmapWordCount(maxSeq);
    allocationSize =
        FIELD_OFFSET(YUME_WRITE_REQUEST, AckedBits) + ((SIZE_T)bitmapWordCount * sizeof(ULONG));

    request = (PYUME_WRITE_REQUEST)DiskAlloc(allocationSize);
    if (request == NULL) {
        return NULL;
    }

    RtlZeroMemory(request, allocationSize);
    request->Srb = Srb;
    request->EventId = EventId;
    request->BaseLba = Lba;
    request->BlockCount = BlockCount;
    request->TotalBytes = DataLength;
    request->MaxSeq = maxSeq;
    request->FinalStatus = STATUS_SUCCESS;
    request->Signature = YUME_WRITE_REQUEST_SIGNATURE;
    RtlInitializeBitMap(&request->AckedBitmap, request->AckedBits, maxSeq);
    RtlClearAllBits(&request->AckedBitmap);
    return request;
}

static
NTSTATUS
DiskInitializeWriteRequestLocked(
    _Inout_ PYUME_WRITE_REQUEST Request,
    _In_ ULONG PayloadBytes
)
{
    ULONG totalSeq;

    if (Request->PayloadBytes != 0) {
        return STATUS_SUCCESS;
    }

    if (PayloadBytes == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    totalSeq = (ULONG)((((UINT64)Request->TotalBytes) + PayloadBytes - 1u) / PayloadBytes);
    if (totalSeq == 0 || totalSeq > Request->MaxSeq) {
        return STATUS_INVALID_PARAMETER;
    }

    Request->PayloadBytes = PayloadBytes;
    Request->TotalSeq = totalSeq;
    return STATUS_SUCCESS;
}

static
PYUME_WRITE_REQUEST
DiskFindNextWritableRequestLocked(
    _Inout_ PYUME_DISK_QUEUE_STATE Queue
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingWrites.Flink;
         entry != &Queue->PendingWrites;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
        if (!NT_SUCCESS(DiskInitializeWriteRequestLocked(request, Queue->WriteSlotPayloadBytes))) {
            continue;
        }

        if (request->NextIssueSeq < request->TotalSeq) {
            return request;
        }
    }

    return NULL;
}

static
PYUME_WRITE_REQUEST
DiskFindWriteRequestByEventIdLocked(
    _In_ const PYUME_DISK_QUEUE_STATE Queue,
    _In_ UINT64 EventId
)
{
    PLIST_ENTRY entry;

    for (entry = Queue->PendingWrites.Flink;
         entry != &Queue->PendingWrites;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
        if (request->EventId == EventId) {
            return request;
        }
    }

    return NULL;
}

/* Settle one write request. Same rule as DiskCompleteReadRequest: a request is
   settled at most once, and only while it still carries its own signature. A
   second settle would complete one SRB twice (disk Event 11,
   RaidUnitCompleteRequest bugcheck), so it is counted and dropped instead. */
VOID
DiskCompleteWriteRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_WRITE_REQUEST Request
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    if (Request->Signature != YUME_WRITE_REQUEST_SIGNATURE) {
        InterlockedIncrement64(&extension->DebugWriteCompletionsRejected);
        return;
    }

    if (InterlockedExchange(&Request->Completed, TRUE) != FALSE) {
        InterlockedIncrement64(&extension->DebugWriteDuplicated);
        return;
    }

    if (NT_SUCCESS(Request->FinalStatus)) {
        InterlockedIncrement64(&extension->DebugWriteRequestsCompleted);
        DiskCompleteScsiSrb(DeviceExtension, Request->Srb, STATUS_SUCCESS, Request->TotalBytes);
    } else {
        InterlockedIncrement64(&extension->DebugWriteRequestsFailed);
        DiskCompleteScsiSrb(DeviceExtension, Request->Srb, Request->FinalStatus, 0);
    }

    DiskTickProgress(extension);
    Request->Signature = 0u;
    DiskFree(Request);
}

/* 挑一个装得下这一片的最小已投槽：4K 写用 64K 槽，大块写才碰 1M 槽，每次投递
   要映射的页数因此跟着实际写大小走。调用者持有 WriteQueueLock，命中时槽已摘链。 */
static
PYUME_POSTED_SLOT
DiskFindSmallestPostedWriteSlotLocked(
    _In_ PLIST_ENTRY SlotList,
    _In_ ULONG FragmentBytes
)
{
    PLIST_ENTRY entry;
    PYUME_POSTED_SLOT best;
    ULONG bestCapacity;
    ULONG requiredCapacity;

    if (FragmentBytes > MAXULONG - (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return NULL;
    }

    requiredCapacity = (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + FragmentBytes;
    best = NULL;
    bestCapacity = 0;

    for (entry = SlotList->Flink; entry != SlotList; entry = entry->Flink) {
        PYUME_POSTED_SLOT candidate;

        candidate = CONTAINING_RECORD(entry, YUME_POSTED_SLOT, Link);
        if (candidate->Capacity < requiredCapacity) {
            continue;
        }

        if (best == NULL || candidate->Capacity < bestCapacity) {
            best = candidate;
            bestCapacity = candidate->Capacity;
        }
    }

    if (best != NULL) {
        RemoveEntryList(&best->Link);
    }

    return best;
}

/* 挑一个装得下这一片的、容量最小的已投批，并在锁内占下一个槽（NextSlot++
   与 InFlight++）。同容量时优先填已经动过的批（NextSlot 最大者），填满了才
   换下一个：并发低于总槽数时，写集中到少数几个批里，这些批能靠「填满」自然
   收摊，不必等应用等不及了再发冲刷；若按批轮转，几十个并发写会摊成几十个
   半满批，每批都要等一次冲刷，延迟由冲刷窗口决定。容量不同时仍选最小容量，
   小块写不会占掉大槽。批次始终留在投递表里，冲刷/取消因此能看见它。
   调用者持有 WriteQueueLock。命中时返回到批和槽号。 */
static
PYUME_WRITE_BATCH
DiskReservePostedWriteBatchLocked(
    _In_ PLIST_ENTRY BatchList,
    _In_ ULONG FragmentBytes,
    _Out_ ULONG* OutSlotIndex
)
{
    PLIST_ENTRY entry;
    PYUME_WRITE_BATCH best;
    ULONG bestCapacity;
    ULONG requiredCapacity;

    *OutSlotIndex = 0;

    if (FragmentBytes > MAXULONG - (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return NULL;
    }

    requiredCapacity = (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + FragmentBytes;
    best = NULL;
    bestCapacity = 0;

    for (entry = BatchList->Flink; entry != BatchList; entry = entry->Flink) {
        PYUME_WRITE_BATCH candidate;

        candidate = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (candidate->SlotCapacity < requiredCapacity ||
            candidate->NextSlot >= candidate->SlotCount) {
            continue;
        }

        if (best == NULL ||
            candidate->SlotCapacity < bestCapacity ||
            (candidate->SlotCapacity == bestCapacity &&
             candidate->NextSlot > best->NextSlot)) {
            best = candidate;
            bestCapacity = candidate->SlotCapacity;
        }
    }

    if (best != NULL) {
        *OutSlotIndex = best->NextSlot++;
        best->InFlight++;
        RemoveEntryList(&best->Link);
        InsertTailList(BatchList, &best->Link);
    }

    return best;
}

PYUME_WRITE_BATCH
DiskFindWriteBatchByIdLocked(
    _In_ const LIST_ENTRY* BatchList,
    _In_ UINT64 BatchId
)
{
    const LIST_ENTRY* entry;

    for (entry = BatchList->Flink; entry != BatchList; entry = entry->Flink) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (batch->BatchId == BatchId) {
            return batch;
        }
    }

    return NULL;
}

/* 一批收摊：先把结果记录写进应用的输出缓冲，再完成 IOCTL。必须在队列锁外
   调用，完成会回调进 KMDF（DISPATCH 级）。 */
VOID
DiskCompleteWriteBatch(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUME_WRITE_BATCH Batch,
    _In_ ULONG FilledCount,
    _In_ ULONG PendingWriteCount,
    _In_ NTSTATUS Status
)
{
    PYUMEDISK_WRITE_BATCH_RESULT result;

    result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)Batch->ResultVa;
    result->FilledCount = FilledCount;
    result->PendingWriteCount = PendingWriteCount;
    DiskCompleteSlot(DeviceExtension, &Batch->Owner, Status);
    DiskFree(Batch);
}

VOID
DiskDrainWriteSlots(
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
        PYUME_WRITE_REQUEST request;
        PYUME_POSTED_SLOT slot;
        PYUME_WRITE_BATCH batch;
        YUME_POSTED_SLOT batchSlot;
        ULONG seq;
        ULONG fragmentBytes;
        ULONG pendingAfter;
        ULONG slotIndex;

        queue = &disk->Queue;
        slot = NULL;
        batch = NULL;
        pendingAfter = 0;

        KeAcquireSpinLock(&queue->WriteQueueLock, &oldIrql);
        request = DiskFindNextWritableRequestLocked(queue);
        if (request == NULL) {
            KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);
            break;
        }

        fragmentBytes = request->TotalBytes -
            (ULONG)((UINT64)request->NextIssueSeq * (UINT64)request->PayloadBytes);
        if (fragmentBytes > request->PayloadBytes) {
            fragmentBytes = request->PayloadBytes;
        }

        /* 批优先：一个批的槽共用一次投递和一次完成，每笔写的固定成本因此按
           批摊薄。批留在投递表里直到收摊，并发到达的写才会落进同一批；占位
           用 InFlight 记账，payload 落地之前任何路径都不能完成它。 */
        batch = DiskReservePostedWriteBatchLocked(
            &queue->PostedWriteBatches,
            fragmentBytes,
            &slotIndex);
        if (batch != NULL) {
            queue->PostedWriteSlotCount--;
            seq = request->NextIssueSeq++;
            if (batch->NextSlot >= batch->SlotCount) {
                batch->PendingAtFull = queue->PendingWriteCount;
            }

            RtlZeroMemory(&batchSlot, sizeof(batchSlot));
            batchSlot.KernelVa = batch->ResultVa +
                YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
                ((UINT64)slotIndex * (UINT64)batch->SlotCapacity);
            batchSlot.Capacity = batch->SlotCapacity;
            batchSlot.TargetId = TargetId;
            batchSlot.SlotType = YumeDiskSlotTypeWrite;
            batchSlot.SlotId = batch->BatchId;
        } else {
            slot = DiskFindSmallestPostedWriteSlotLocked(&queue->PostedWriteSlots, fragmentBytes);
            if (slot == NULL) {
                /* 没有装得下这一片的槽或批：留着请求，等下一次投递再发。 */
                KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);
                break;
            }

            queue->PostedWriteSlotCount--;
            seq = request->NextIssueSeq++;
        }
        KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

        if (batch != NULL) {
            BOOLEAN written;
            BOOLEAN complete;
            ULONG filledAfter;
            NTSTATUS completeStatus;

            written = NT_SUCCESS(DiskWriteWriteSlotPayload(
                request->Srb->DataBuffer,
                request->EventId,
                request->BaseLba,
                request->TotalBytes,
                request->PayloadBytes,
                request->TotalSeq,
                seq,
                disk->SectorSize,
                &batchSlot));
            if (written) {
                InterlockedIncrement64(&extension->DebugWriteFragmentsIssued);
                DiskTickProgress(extension);
            } else {
                /* 槽容量由选择函数保证，写失败等于协议被破坏：把该槽的头部
                   清零，应用按头校验会跳过它，批里其余槽照常交付。 */
                RtlZeroMemory(
                    (PVOID)(ULONG_PTR)batchSlot.KernelVa,
                    (SIZE_T)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE);
            }

            complete = FALSE;
            filledAfter = 0;
            completeStatus = STATUS_SUCCESS;

            KeAcquireSpinLock(&queue->WriteQueueLock, &oldIrql);
            batch->InFlight--;
            /* 满批、被冲刷、被取消，三者任一成立且没有在写的槽，就在这里收摊。
               NextSlot 只增不减，所以此刻的 NextSlot 就是批里连续有效的槽数。 */
            if ((batch->InFlight == 0) &&
                ((batch->NextSlot >= batch->SlotCount) ||
                 batch->FlushRequested ||
                 batch->CancelRequested)) {
                RemoveEntryList(&batch->Link);
                queue->PostedWriteSlotCount -= (batch->SlotCount - batch->NextSlot);
                filledAfter = batch->NextSlot;
                pendingAfter = (batch->PendingAtFull != 0)
                    ? batch->PendingAtFull
                    : queue->PendingWriteCount;
                if (batch->CancelRequested) {
                    completeStatus = STATUS_CANCELLED;
                }
                complete = TRUE;
            }
            KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

            if (complete) {
                DiskCompleteWriteBatch(
                    DeviceExtension,
                    batch,
                    filledAfter,
                    pendingAfter,
                    completeStatus);
            }

            continue;
        }

        if (NT_SUCCESS(DiskWriteWriteSlotPayload(
                request->Srb->DataBuffer,
                request->EventId,
                request->BaseLba,
                request->TotalBytes,
                request->PayloadBytes,
                request->TotalSeq,
                seq,
                disk->SectorSize,
                slot))) {
            InterlockedIncrement64(&extension->DebugWriteFragmentsIssued);
            DiskTickProgress(extension);
            DiskCompleteSlot(DeviceExtension, &slot->Owner, STATUS_SUCCESS);
        } else {
            DiskCompleteSlot(DeviceExtension, &slot->Owner, STATUS_BUFFER_TOO_SMALL);
        }

        DiskFree(slot);
    }
}

/* 把该 target 上所有已填过数据的批提前收回：应用在窗口里等不到满批时调用。
   一个槽都没填的批留在原地，它没有东西可报，拆掉只会让到达的写暂时无处可放。 */
VOID
DiskFlushWriteBatches(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_DISK_QUEUE_STATE queue;
    LIST_ENTRY batches;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];
    queue = &disk->Queue;
    InitializeListHead(&batches);

    KeAcquireSpinLock(&queue->WriteQueueLock, &oldIrql);
    entry = queue->PostedWriteBatches.Flink;
    while (entry != &queue->PostedWriteBatches) {
        PLIST_ENTRY next;
        PYUME_WRITE_BATCH batch;

        next = entry->Flink;
        batch = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (batch->NextSlot != 0) {
            if (batch->InFlight == 0) {
                RemoveEntryList(&batch->Link);
                queue->PostedWriteSlotCount -= (batch->SlotCount - batch->NextSlot);
                InsertTailList(&batches, &batch->Link);
            } else {
                /* 还有 payload 在写：标记一下，最后一个写完的排水调用收摊。 */
                batch->FlushRequested = TRUE;
            }
        }
        entry = next;
    }
    KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

    while (!IsListEmpty(&batches)) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&batches), YUME_WRITE_BATCH, Link);
        DiskCompleteWriteBatch(
            DeviceExtension,
            batch,
            batch->NextSlot,
            0u,
            STATUS_SUCCESS);
    }
}

NTSTATUS
DiskHandleWriteBatchIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_WRITE_BATCH request;
    PYUME_DISK disk;
    PYUME_WRITE_BATCH batch;
    PYUMEDISK_WRITE_BATCH_RESULT result;
    KIRQL oldIrql;
    UINT64 required;
    ULONG writePayloadBytes;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_WRITE_BATCH)Message->Payload;
    if (request->KernelVa == 0ull ||
        request->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS ||
        request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS ||
        Message->Header.PayloadLength <
            (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(request->AckCount)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Capacity is the output buffer the proxy handed over, not anything in the
       message; the input side is bounded by PayloadLength above. */
    required = YUMEDISK_WRITE_BATCH_SIZE(request->SlotCount, request->SlotCapacity);
    if (required > (UINT64)request->Capacity) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    disk = &extension->Disk[Message->Header.TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)request->KernelVa;
    result->FilledCount = 0;
    result->PendingWriteCount = 0;
    result->AckFailureCount = 0;
    result->AckFailureStatus = 0;

    /* Settle the acks this poster carried before posting its new slots, the
       same order the read batch uses. The SRBs they complete are released
       outside the queue lock, before the batch is inserted. */
    if (request->AckCount != 0u) {
        const YUMEDISK_WRITE_ACK_RANGE* ranges;
        LIST_ENTRY deferredWriteCompletions;
        ULONG rangeIndex;
        UINT32 failureCount;
        LONG failureStatus;

        ranges = (const YUMEDISK_WRITE_ACK_RANGE*)(request + 1);
        failureCount = 0u;
        failureStatus = 0;

        InitializeListHead(&deferredWriteCompletions);
        for (rangeIndex = 0u; rangeIndex < request->AckCount; ++rangeIndex) {
            NTSTATUS rangeStatus;

            rangeStatus = DiskSettleWriteAckRange(
                extension,
                disk,
                &ranges[rangeIndex],
                &deferredWriteCompletions);
            if (!NT_SUCCESS(rangeStatus)) {
                if (failureCount == 0u) {
                    failureStatus = rangeStatus;
                }
                failureCount += 1u;
            }
        }
        DiskCompleteDeferredWriteCompletions(DeviceExtension, &deferredWriteCompletions);

        result->AckFailureCount = failureCount;
        result->AckFailureStatus = failureStatus;
    }

    if (request->SlotCount == 0) {
        DiskFlushWriteBatches(DeviceExtension, (UCHAR)Message->Header.TargetId);
        return STATUS_SUCCESS;
    }

    if (Message->Header.TxId == 0ull ||
        request->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, request->SlotCapacity);
    if (writePayloadBytes == 0) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    batch = (PYUME_WRITE_BATCH)DiskAlloc(sizeof(*batch));
    if (batch == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(batch, sizeof(*batch));
    batch->Owner = *Owner;
    batch->BatchId = Message->Header.TxId;
    batch->ResultVa = request->KernelVa;
    batch->ResultCapacity = request->Capacity;
    batch->SlotCount = request->SlotCount;
    batch->SlotCapacity = request->SlotCapacity;
    batch->NextSlot = 0;
    batch->GroupId = request->GroupId;

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 批只放大拆分粒度：请求按见过的最大槽切片，槽的选择在排水里按「装得下
       这一片的最小槽/批」做。 */
    if (disk->Queue.WriteSlotPayloadBytes < writePayloadBytes) {
        disk->Queue.WriteSlotPayloadBytes = writePayloadBytes;
    }
    InsertTailList(&disk->Queue.PostedWriteBatches, &batch->Link);
    disk->Queue.PostedWriteSlotCount += batch->SlotCount;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskTickProgress(extension);
    DiskDrainWriteSlots(DeviceExtension, (UCHAR)Message->Header.TargetId);
    return STATUS_PENDING;
}

NTSTATUS
DiskQueueWriteSrb(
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
    PYUME_WRITE_REQUEST request;
    KIRQL oldIrql;
    UINT64 probeStart;

    probeStart = DiskWriteProbeTicks();

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    request = DiskAllocWriteRequest(
        Srb,
        DiskNextEventId(extension),
        Lba,
        BlockCount,
        DataLength,
        disk->SectorSize);
    if (request == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    InsertTailList(&disk->Queue.PendingWrites, &request->Link);
    disk->Queue.PendingWriteCount++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    InterlockedIncrement64(&extension->DebugWriteRequestsQueued);
    DiskTickProgress(extension);
    DiskDrainWriteSlots(DeviceExtension, TargetId);
    InterlockedAdd64(
        &extension->DebugReadAckTicks,
        (LONG64)(DiskWriteProbeTicks() - probeStart));
    InterlockedIncrement64(&extension->DebugReadAckSamples);
    return STATUS_PENDING;
}

/* Settle one ack range: find the write request it belongs to, mark the range
   acked, and hand the request to the deferred list when this range completes
   it. Returns the range status; the caller turns a failure into either a
   per-range failure entry (standalone ack command) or an aggregate count
   (piggybacked on a write batch). The spin lock is dropped before anything
   completes, so this is safe on every control path. */
static
NTSTATUS
DiskSettleWriteAckRange(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ const YUMEDISK_WRITE_ACK_RANGE* Range,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
)
{
    PYUME_WRITE_REQUEST completedRequest;
    NTSTATUS rangeStatus;
    KIRQL oldIrql;
    UINT64 endSeq64;

    completedRequest = NULL;
    rangeStatus = STATUS_SUCCESS;
    endSeq64 = (UINT64)Range->SeqBase + Range->SeqCount;

    if (Range->EventId == 0 ||
        Range->SeqCount == 0 ||
        endSeq64 > MAXULONG) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Direct ack: the app left the payload in the batch output buffer and
       pointed MediaVa at its backing store. Copy it here, on the submitter's
       thread and in the submitter's process context, before the SRB is
       allowed to complete. The copy is idempotent, so doing it before the
       bookkeeping checks below costs nothing when the ack turns out to be a
       duplicate; the addresses are app-supplied on the same trust as the
       batch's own KernelVa. */
    if ((Range->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0u &&
        NT_SUCCESS(Range->IoStatus)) {
        if (Range->SourceVa == 0ull ||
            Range->MediaVa == 0ull ||
            Range->DataLength == 0u ||
            Range->DataLength > YUMEDISK_SCSI_MAX_TRANSFER_BYTES) {
            return STATUS_INVALID_PARAMETER;
        }

        RtlCopyMemory(
            (PVOID)(ULONG_PTR)Range->MediaVa,
            (const VOID*)(ULONG_PTR)Range->SourceVa,
            (SIZE_T)Range->DataLength);
    }

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    {
        PYUME_WRITE_REQUEST request;
        ULONG seq;

        request = DiskFindWriteRequestByEventIdLocked(&Disk->Queue, Range->EventId);
        if (request == NULL) {
            rangeStatus = STATUS_NOT_FOUND;
        } else if (!NT_SUCCESS(DiskInitializeWriteRequestLocked(request, Disk->Queue.WriteSlotPayloadBytes))) {
            rangeStatus = STATUS_INVALID_PARAMETER;
        } else if (endSeq64 > request->TotalSeq || endSeq64 > request->NextIssueSeq) {
            rangeStatus = STATUS_INVALID_PARAMETER;
        } else {
            for (seq = Range->SeqBase; seq < (ULONG)endSeq64; ++seq) {
                if (RtlCheckBit(&request->AckedBitmap, seq)) {
                    rangeStatus = STATUS_INVALID_PARAMETER;
                    break;
                }
            }

            if (NT_SUCCESS(rangeStatus)) {
                for (seq = Range->SeqBase; seq < (ULONG)endSeq64; ++seq) {
                    RtlSetBits(&request->AckedBitmap, seq, 1);
                }

                request->AckedCount += Range->SeqCount;
                InterlockedAdd64(&Extension->DebugWriteAcksApplied, Range->SeqCount);

                if (!NT_SUCCESS(Range->IoStatus)) {
                    request->FinalStatus = Range->IoStatus;
                    RemoveEntryList(&request->Link);
                    Disk->Queue.PendingWriteCount--;
                    DiskResetWriteSlotShapeLocked(&Disk->Queue);
                    completedRequest = request;
                } else if (request->AckedCount == request->TotalSeq) {
                    RemoveEntryList(&request->Link);
                    Disk->Queue.PendingWriteCount--;
                    DiskResetWriteSlotShapeLocked(&Disk->Queue);
                    completedRequest = request;
                }
            }
        }
    }
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);

    if (NT_SUCCESS(rangeStatus) && completedRequest != NULL) {
        InsertTailList(DeferredWriteCompletions, &completedRequest->Link);
        DiskTickProgress(Extension);
    }

    return rangeStatus;
}

NTSTATUS
DiskHandleWriteAckBatchIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUMEDISK_WRITE_ACK_BATCH batch;
    PYUMEDISK_WRITE_ACK_BATCH_RESULT result;
    YUMEDISK_WRITE_ACK_FAILURE failures[YUMEDISK_WRITE_ACK_MAX_RANGES];
    ULONG index;
    ULONG failureCount;
    ULONG payloadCapacity;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId) ||
        Message->Header.PayloadLength < (ULONG)YUMEDISK_WRITE_ACK_BATCH_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    batch = (PYUMEDISK_WRITE_ACK_BATCH)Message->Payload;
    if (batch->RangeCount == 0 ||
        batch->RangeCount > YUMEDISK_WRITE_ACK_MAX_RANGES ||
        Message->Header.PayloadLength < (ULONG)YUMEDISK_WRITE_ACK_BATCH_SIZE(batch->RangeCount)) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadCapacity = Message->Header.Size - YUMEDISK_MESSAGE_BASE_SIZE;
    disk = &extension->Disk[Message->Header.TargetId];
    result = (PYUMEDISK_WRITE_ACK_BATCH_RESULT)Message->Payload;
    failureCount = 0;

    for (index = 0; index < batch->RangeCount; ++index) {
        NTSTATUS rangeStatus;

        rangeStatus = DiskSettleWriteAckRange(
            extension,
            disk,
            &batch->Ranges[index],
            DeferredWriteCompletions);
        if (!NT_SUCCESS(rangeStatus)) {
            if (YUMEDISK_WRITE_ACK_BATCH_RESULT_SIZE(failureCount + 1) > payloadCapacity) {
                return STATUS_BUFFER_TOO_SMALL;
            }

            failures[failureCount].RangeIndex = index;
            failures[failureCount].Status = rangeStatus;
            failureCount++;
        }
    }

    DiskInitMessageStatus(
        Message,
        YumeDiskCommandWriteAckBatch,
        STATUS_SUCCESS,
        (failureCount == 0) ? 0 : YUMEDISK_WRITE_ACK_BATCH_RESULT_SIZE(failureCount));
    if (failureCount != 0) {
        result->FailureCount = failureCount;
        result->Reserved = 0;
        RtlCopyMemory(
            result->Failures,
            failures,
            ((SIZE_T)failureCount) * sizeof(YUMEDISK_WRITE_ACK_FAILURE));
    }

    return STATUS_SUCCESS;
}

VOID
DiskCompleteDeferredWriteCompletions(
    _In_ PVOID DeviceExtension,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
)
{
    while (!IsListEmpty(DeferredWriteCompletions)) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(DeferredWriteCompletions), YUME_WRITE_REQUEST, Link);
        DiskCompleteWriteRequest(DeviceExtension, request);
    }
}
