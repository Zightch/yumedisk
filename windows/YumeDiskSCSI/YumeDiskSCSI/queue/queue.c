#include "queue.h"
#include "internal.h"
#include "read/batch.h"
#include "read/read.h"
#include "slot/slot.h"
#include "write/write.h"

#include "..\\core\\memory.h"

static
PYUME_READ_BATCH
DiskRemoveReadBatchByIdLocked(
    _Inout_ PLIST_ENTRY BatchList,
    _In_ UINT64 BatchId
)
{
    PLIST_ENTRY entry;

    for (entry = BatchList->Flink; entry != BatchList; entry = entry->Flink) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(entry, YUME_READ_BATCH, Link);
        if (batch->BatchId == BatchId) {
            RemoveEntryList(&batch->Link);
            return batch;
        }
    }

    return NULL;
}

NTSTATUS
DiskHandleCancelSlotIoctl(
    _In_ PVOID DeviceExtension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_CANCEL_SLOT cancelSlot;
    PYUME_DISK disk;
    PYUME_READ_BATCH removedBatch;
    PYUME_WRITE_BATCH removedWriteBatch;
    BOOLEAN deferredWriteBatch;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*cancelSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    cancelSlot = (PYUMEDISK_CANCEL_SLOT)Message->Payload;
    if (cancelSlot->TargetId != Message->Header.TargetId ||
        cancelSlot->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(cancelSlot->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[cancelSlot->TargetId];
    removedBatch = NULL;
    removedWriteBatch = NULL;
    deferredWriteBatch = FALSE;

    /* A read slot only exists inside a batch, and the app names the batch by
       the TxId it submitted it with. Cancelling takes the whole batch: the
       owner request completes once with however many events it had filled. */
    if (cancelSlot->SlotType == YumeDiskSlotTypeRead) {
        KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
        removedBatch = DiskRemoveReadBatchByIdLocked(
            &disk->Queue.PostedReadBatches,
            cancelSlot->SlotId);
        if (removedBatch != NULL) {
            disk->Queue.PostedReadSlotCount -=
                (removedBatch->SlotCount - removedBatch->NextSlot);
        }
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

        if (removedBatch == NULL) {
            return STATUS_NOT_FOUND;
        }

        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)removedBatch->ResultVa)->EventCount =
            removedBatch->NextSlot;
        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)removedBatch->ResultVa)->PendingReadCount = 0;
        DiskCompleteSlot(DeviceExtension, &removedBatch->Owner, STATUS_CANCELLED);
        DiskFree(removedBatch);
        DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    if (cancelSlot->SlotType != YumeDiskSlotTypeWrite) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 写槽只以批的形式投递，批身份是提交时的 TxId。批里还有 payload 在写时
       只打取消标记，由最后一个写完的排水调用收摊，不能在这里完成它。 */
    removedWriteBatch = DiskFindWriteBatchByIdLocked(
        &disk->Queue.PostedWriteBatches,
        cancelSlot->SlotId);
    if (removedWriteBatch != NULL) {
        if (removedWriteBatch->InFlight != 0) {
            removedWriteBatch->CancelRequested = TRUE;
            removedWriteBatch = NULL;
            deferredWriteBatch = TRUE;
        } else {
            RemoveEntryList(&removedWriteBatch->Link);
            disk->Queue.PostedWriteSlotCount -=
                (removedWriteBatch->SlotCount - removedWriteBatch->NextSlot);
            DiskResetWriteSlotShapeLocked(&disk->Queue);
        }
    }
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    if (removedWriteBatch != NULL) {
        DiskCompleteWriteBatch(
            DeviceExtension,
            removedWriteBatch,
            removedWriteBatch->NextSlot,
            0u,
            STATUS_CANCELLED);
        DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    if (deferredWriteBatch) {
        /* 批还在写 payload，会在排水里带着 NextSlot 完成。 */
        DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    return STATUS_NOT_FOUND;
}
