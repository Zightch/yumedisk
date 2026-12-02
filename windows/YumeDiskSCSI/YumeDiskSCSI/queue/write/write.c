#include "write.h"

#include "..\internal.h"
#include "..\slot\slot.h"
#include "..\..\core\memory.h"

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
    /* EventId 不在这里取：取号必须和插入 PendingWrites 在同一把
       WriteQueueLock 里完成（见 DiskQueueWriteSrb），否则 flush 可能取到
       已包含这笔的水位却还看不到它。Queued 由入队路径置位。 */
    request->EventId = 0ull;
    request->ReferenceCount = 1;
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
   RaidUnitCompleteRequest bugcheck), so the SRB completion is skipped and only
   the caller's reference is returned. Every caller owns one reference; this
   routine always returns that reference, even when another path already
   completed the SRB. */
VOID
DiskCompleteWriteRequest(
    _In_ PVOID DeviceExtension,
    _In_ PYUME_WRITE_REQUEST Request
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    if (Request->Signature != YUME_WRITE_REQUEST_SIGNATURE) {
        /* 另一条路径已经完成并清了签名。内存因调用者的引用还活着，只需
           归还这一份引用。 */
        DiskReleaseWriteRequest(Request);
        return;
    }

    if (InterlockedExchange(&Request->Completed, TRUE) == FALSE) {
        if (NT_SUCCESS(Request->FinalStatus)) {
            DiskCompleteScsiSrb(DeviceExtension, Request->Srb, STATUS_SUCCESS, Request->TotalBytes);
        } else {
            DiskCompleteScsiSrb(DeviceExtension, Request->Srb, Request->FinalStatus, 0);
        }

        Request->Signature = 0u;
    }

    DiskReleaseWriteRequest(Request);
}

VOID
DiskReleaseWriteRequest(
    _In_ PYUME_WRITE_REQUEST Request
)
{
    if (InterlockedDecrement(&Request->ReferenceCount) == 0) {
        DiskFree(Request);
    }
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
        PYUME_WRITE_BATCH batch;
        YUME_POSTED_SLOT batchSlot;
        ULONG seq;
        ULONG fragmentBytes;
        ULONG pendingAfter;
        ULONG slotIndex;

        queue = &disk->Queue;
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

        /* 一个批的槽共用一次投递和一次完成，每笔写的固定成本因此按批摊薄。
           批留在投递表里直到收摊，并发到达的写才会落进同一批；占位用
           InFlight 记账，payload 落地之前任何路径都不能完成它。 */
        batch = DiskReservePostedWriteBatchLocked(
            &queue->PostedWriteBatches,
            fragmentBytes,
            &slotIndex);
        if (batch == NULL) {
            /* 没有装得下这一片的批：留着请求，等下一次投递再发。 */
            KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);
            break;
        }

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
        KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

        {
            BOOLEAN complete;
            ULONG filledAfter;
            NTSTATUS completeStatus;

            if (!NT_SUCCESS(DiskWriteWriteSlotPayload(
                    request->Srb->DataBuffer,
                    request->EventId,
                    request->BaseLba,
                    request->TotalBytes,
                    request->PayloadBytes,
                    request->TotalSeq,
                    seq,
                    disk->SectorSize,
                    &batchSlot))) {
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
        }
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
    /* 入口检查通过后 target 可能刚被移除：在入队锁内复查。 */
    if (disk->Removing || !disk->Present || !disk->Configured) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(batch);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    /* 批只放大拆分粒度：请求按见过的最大槽切片，槽的选择在排水里按「装得下
       这一片的最小槽/批」做。 */
    if (disk->Queue.WriteSlotPayloadBytes < writePayloadBytes) {
        disk->Queue.WriteSlotPayloadBytes = writePayloadBytes;
    }
    InsertTailList(&disk->Queue.PostedWriteBatches, &batch->Link);
    disk->Queue.PostedWriteSlotCount += batch->SlotCount;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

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


    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[TargetId];
    /* 弹出等待或 reset 暂停期间不再接收批量写：返回 STATUS_CANCELLED，
       由 SCSI 入口映射成 ABORTED COMMAND。入口这次读只是快速拒绝，锁内
       还会再查一次；reset 的暂停从取水位之前开始，覆盖所有写入口，因此
       暂停之后不会再有 EventId > 水位的写进入 PendingWrites。 */
    if (DiskIsEjectPending(disk) || disk->DirectWritePause != 0) {
        return STATUS_CANCELLED;
    }
    if (disk->Removing || !disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    request = DiskAllocWriteRequest(
        Srb,
        Lba,
        BlockCount,
        DataLength,
        disk->SectorSize);
    if (request == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 弹出等待和 reset 暂停都在写队列锁内复查：入口检查通过后、真正入队
       前，reset 可能已经暂停并取过水位；这次写不能拿着更大的 EventId 溜进
       PendingWrites，否则它被 reset 摘除后仍可能在锁外复制，等待按水位过滤
       会漏掉它。Removing / Present 变化的拒绝仍按设备不存在处理。 */
    if (DiskIsEjectPending(disk) || disk->DirectWritePause != 0) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(request);
        return STATUS_CANCELLED;
    }
    if (disk->Removing || !disk->Present || !disk->Configured) {
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
        DiskFree(request);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    /* 取号和入队必须同处这一个临界区：flush/弹出在 WriteQueueLock 下取
       NextEventId 水位，再在下一轮扫描 PendingWrites。若先取号、后入队，
       水位可能已经包含这笔写而扫描还看不到它，SYNCHRONIZE CACHE 会提前
       判定排空。直写路径（DiskMediaTryServe）也遵循同一规则。 */
    request->EventId = DiskNextEventId(extension);
    /* 实例号在写队列锁内取快照：DIRECT ACK 屏障按 EventId 水位加实例号
       过滤，target 复用后旧请求仍带着入队时的实例号。 */
    request->Instance = DiskSnapshotInstance(disk);
    InterlockedExchange(&request->Queued, TRUE);
    InsertTailList(&disk->Queue.PendingWrites, &request->Link);
    disk->Queue.PendingWriteCount++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskDrainWriteSlots(DeviceExtension, TargetId);
    return STATUS_PENDING;
}

/* Settle one ack range: find the write request it belongs to, mark the range
   acked, and hand the request to the deferred list when this range completes
   it. Returns the range status; the caller turns a failure into either a
   per-range failure entry (standalone ack command) or an aggregate count
   (piggybacked on a write batch). The spin lock is dropped before anything
   completes, so this is safe on every control path.

   锁顺序/IRQL：只取 Disk->Queue.WriteQueueLock；锁外只做一次宿主映射到介质
   的 RtlCopyMemory，不再取任何自旋锁。本函数跑在提交 ACK 的 PASSIVE 上下文，
   减计数时才短暂把 IRQL 抬到 DISPATCH。
   引用/计数时序：
   - 每个 direct ACK 在锁内先 DirectCopiesPending++、多拿一份引用，再锁外
     拷贝；拷贝结束回同一把锁 DirectCopiesPending--。请求只有在
     AckedCount == TotalSeq 且 DirectCopiesPending == 0 时才离开
     PendingWrites，因此先记账的拷贝结束得早不会提前完成请求，最后一片先
     记账也不会抢在更早的拷贝前面摘除。
   - 摘除后队列所有权引用交给 DeferredWriteCompletions；拷贝自己的引用由
     拷贝线程归还。reset 已把请求摘走（Queued 为假）时，最后一个拷贝负责
     按 reset 写好的 FinalStatus 完成 SRB，Completed 挡住重复完成。 */
static
NTSTATUS
DiskSettleWriteAckRange(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ const YUMEDISK_WRITE_ACK_RANGE* Range,
    _Inout_ PLIST_ENTRY DeferredWriteCompletions
)
{
    PYUME_WRITE_REQUEST request;
    PYUME_WRITE_REQUEST completedRequest;
    NTSTATUS rangeStatus;
    KIRQL oldIrql;
    UINT64 endSeq64;
    BOOLEAN copyDirect;
    BOOLEAN copyCounted;
    BOOLEAN removedByCopy;
    BOOLEAN completeAborted;
    BOOLEAN releaseQueueRef;
    ULONG seq;

    request = NULL;
    completedRequest = NULL;
    rangeStatus = STATUS_SUCCESS;
    endSeq64 = (UINT64)Range->SeqBase + Range->SeqCount;
    copyDirect = FALSE;
    copyCounted = FALSE;
    removedByCopy = FALSE;
    completeAborted = FALSE;
    releaseQueueRef = FALSE;

    if (Range->EventId == 0 ||
        Range->SeqCount == 0 ||
        endSeq64 > MAXULONG) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Direct ack 的地址和长度先校验。真正的拷贝要等锁内确认这是该 range 的
       第一次结算；重复 ACK 只返回错误，不会再拷一次。 */
    copyDirect = ((Range->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0u &&
        NT_SUCCESS(Range->IoStatus));
    if (copyDirect) {
        if (Range->SourceVa == 0ull ||
            Range->MediaVa == 0ull ||
            Range->DataLength == 0u ||
            Range->DataLength > YUMEDISK_SCSI_MAX_TRANSFER_BYTES) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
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

            /* 先加计数再放锁：reset 的水位扫描在同一把锁下，能看到“已经
               决定拷贝、还没开始拷”的请求。每个拷贝各拿一份引用，reset 或
               失败路径释放队列所有权后，拷贝线程仍能安全访问请求。 */
            if (copyDirect) {
                request->DirectCopiesPending += 1;
                if (!request->CopyTracked) {
                    InsertTailList(
                        &Disk->Media.DirectCopyRequests,
                        &request->CopyLink);
                    request->CopyTracked = TRUE;
                }
                InterlockedIncrement(&request->ReferenceCount);
                copyCounted = TRUE;
            }

            if (!NT_SUCCESS(Range->IoStatus)) {
                /* 失败：先写 FinalStatus 并摘队（Queued=FALSE），但不能在这里
                   完成 SRB：更早的成功分片可能正在锁外把字节写进介质，此时
                   向上层报失败会允许它重试，而旧拷贝随后才落盘，覆盖重试的
                   结果。计数为 0 时把队列所有权引用交给延迟完成链；否则在
                   锁外归还队列所有权，由最后一个拷贝走 completeAborted 按
                   失败状态完成。每条路径各持有自己的引用，Completed 挡住
                   重复完成。
                   “失败分片先到、成功拷贝后结束”由最后一个拷贝完成；
                   “成功拷贝先结束、最后失败分片到达”时计数已为 0，由本
                   分支直接交给延迟完成链。 */
                request->FinalStatus = Range->IoStatus;
                RemoveEntryList(&request->Link);
                InterlockedExchange(&request->Queued, FALSE);
                Disk->Queue.PendingWriteCount--;
                DiskResetWriteSlotShapeLocked(&Disk->Queue);
                if (request->DirectCopiesPending == 0) {
                    completedRequest = request;
                } else {
                    releaseQueueRef = TRUE;
                }
            } else if (request->AckedCount == request->TotalSeq &&
                       request->DirectCopiesPending == 0) {
                /* 最后一笔不是 direct（或 direct 拷贝已在别的线程结束），
                   并且没有未完成的拷贝：现在才离开 PendingWrites。direct 的
                   最后一笔刚加过计数，不会走到这里。 */
                RemoveEntryList(&request->Link);
                InterlockedExchange(&request->Queued, FALSE);
                Disk->Queue.PendingWriteCount--;
                DiskResetWriteSlotShapeLocked(&Disk->Queue);
                completedRequest = request;
            }
        }
    }
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);

    /* 失败分片先到、成功拷贝还没结束时，队列所有权在这里归还；请求至少
       被一个尚未结束的拷贝引用撑着，最后一个拷贝会按 FinalStatus 完成 SRB。
       从这里起不再访问 request。 */
    if (releaseQueueRef) {
        DiskReleaseWriteRequest(request);
    }

    if (!NT_SUCCESS(rangeStatus)) {
        return rangeStatus;
    }

    /* Direct ack: the app left the payload in the batch output buffer and
       pointed MediaVa at its backing store. Copy it here, on the submitter's
       thread and in the submitter's process context, after the bookkeeping
       above confirmed this range was settled for the first time. A duplicate
       ack is rejected inside the lock, so it never reaches this copy. */
    if (copyCounted) {
        RtlCopyMemory(
            (PVOID)(ULONG_PTR)Range->MediaVa,
            (const VOID*)(ULONG_PTR)Range->SourceVa,
            (SIZE_T)Range->DataLength);

        /* 介质已经写完，回锁内归还这次拷贝的计数。只有计数归零、且所有
           分片都已 ack 才摘除；最后一个结束的拷贝负责摘除并完成。 */
        KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
        if (request->DirectCopiesPending != 0) {
            request->DirectCopiesPending -= 1;
        }
        if (request->DirectCopiesPending == 0) {
            if (request->CopyTracked) {
                RemoveEntryList(&request->CopyLink);
                request->CopyTracked = FALSE;
            }

            if (InterlockedCompareExchange(&request->Queued, TRUE, TRUE) == TRUE) {
                if (request->AckedCount == request->TotalSeq) {
                    /* 最后一个拷贝负责摘除：队列所有权引用交给延迟完成链，
                       本线程只归还自己的拷贝引用。 */
                    RemoveEntryList(&request->Link);
                    InterlockedExchange(&request->Queued, FALSE);
                    Disk->Queue.PendingWriteCount--;
                    DiskResetWriteSlotShapeLocked(&Disk->Queue);
                    removedByCopy = TRUE;
                }
            } else {
                /* reset/失败路径已经摘走并写好 FinalStatus：由最后一个拷贝
                   完成 SRB，本线程的引用交给完成路径归还。 */
                completeAborted = TRUE;
            }
        }
        KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);

        if (removedByCopy) {
            InsertTailList(DeferredWriteCompletions, &request->Link);
            DiskReleaseWriteRequest(request);
        } else if (completeAborted) {
            DiskCompleteWriteRequest(Extension, request);
        } else {
            DiskReleaseWriteRequest(request);
        }
    }

    if (completedRequest != NULL) {
        InsertTailList(DeferredWriteCompletions, &completedRequest->Link);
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
