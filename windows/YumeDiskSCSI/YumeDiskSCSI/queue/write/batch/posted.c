#include "..\\internal.h"

/* 挑一个装得下这一片的、容量最小的已投批，并在锁内占下一个槽（NextSlot++
   与 InFlight++）。同容量时优先填已经动过的批（NextSlot 最大者），填满了才
   换下一个：并发低于总槽数时，写集中到少数几个批里，这些批能靠「填满」自然
   收摊，不必等应用等不及了再发冲刷；若按批轮转，几十个并发写会摊成几十个
   半满批，每批都要等一次冲刷，延迟由冲刷窗口决定。容量不同时仍选最小容量，
   小块写不会占掉大槽。批次始终留在投递表里，冲刷/取消因此能看见它。
   调用者持有 WriteQueueLock。命中时返回到批和槽号。 */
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
    NTSTATUS resultStatus;

    /* 结果头写在应用的输出缓冲里：直连端点上它是提交进程的用户地址，
       失效时按缓冲错误完成，不让缺页进蓝屏。批已经离开所有队列，这里
       只需要给出确定状态。 */
    resultStatus = Status;
    result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)Batch->ResultVa;
    __try {
        result->FilledCount = FilledCount;
        result->PendingWriteCount = PendingWriteCount;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        resultStatus = STATUS_INVALID_USER_BUFFER;
    }
    DiskCompleteSlot(DeviceExtension, &Batch->Owner, resultStatus);
    DiskFree(Batch);
}

/* 校验通过的一副写批在锁内挂进投递表，再交给排水把等待中的写填进去。槽容量
   决定本批能承载的最大切片，队列按见过的最大值统一切片；实际选槽仍由
   DiskReservePostedWriteBatchLocked 按片长挑最小容量的批。 */
NTSTATUS
DiskPostWriteBatch(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _In_ PYUMEDISK_WRITE_BATCH Request,
    _In_ UCHAR TargetId,
    _In_ UINT64 TxId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_WRITE_BATCH batch;
    ULONG writePayloadBytes;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    disk = &extension->Disk[TargetId];

    writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, Request->SlotCapacity);
    if (writePayloadBytes == 0) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    batch = (PYUME_WRITE_BATCH)DiskAlloc(sizeof(*batch));
    if (batch == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(batch, sizeof(*batch));
    batch->Owner = *Owner;
    batch->BatchId = TxId;
    batch->ResultVa = Request->KernelVa;
    batch->ResultCapacity = Request->Capacity;
    batch->SlotCount = Request->SlotCount;
    batch->SlotCapacity = Request->SlotCapacity;
    batch->NextSlot = 0;
    batch->GroupId = Request->GroupId;

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 入口检查通过后 target 可能刚被移除：在入队锁内复查。 */
    if (DiskIsRemoving(disk) || !DiskIsPresent(disk) || !disk->Configured) {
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
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskDrainWriteSlots(DeviceExtension, TargetId);
    return STATUS_PENDING;
}
