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
DiskHandleSubmitSlotIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUMEDISK_SUBMIT_SLOT submitSlot;
    YUMEDISK_SLOT_DESCRIPTOR* slotDescriptor;
    PYUME_DISK disk;
    PYUME_POSTED_SLOT postedSlot;
    KIRQL oldIrql;
    ULONG writePayloadBytes;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.PayloadLength < sizeof(*submitSlot)) {
        return STATUS_INVALID_PARAMETER;
    }

    submitSlot = (PYUMEDISK_SUBMIT_SLOT)Message->Payload;
    slotDescriptor = &submitSlot->Slot;
    if (slotDescriptor->SessionId != Message->Header.SessionId ||
        slotDescriptor->TargetId != Message->Header.TargetId ||
        slotDescriptor->KernelVa == 0 ||
        slotDescriptor->TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(slotDescriptor->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &extension->Disk[slotDescriptor->TargetId];
    if (!disk->Present || !disk->Configured) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    /* Read slots never travel singly: the batch command carries them together
       with the acks of the previous batch, see read/batch.c. */
    if (slotDescriptor->SlotType != YumeDiskSlotTypeWrite) {
        return STATUS_INVALID_PARAMETER;
    }

    writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, slotDescriptor->Capacity);
    if (writePayloadBytes == 0) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    postedSlot = DiskAllocPostedSlot(Owner, slotDescriptor);
    if (postedSlot == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    writePayloadBytes = DiskComputeWritePayloadBytes(disk->SectorSize, slotDescriptor->Capacity);
    /* 槽可以有大有小：小槽省掉每笔投递的映射成本，大槽让大块写不被拆碎。
       请求的拆分粒度取见过的最大槽，槽的选择在 DiskDrainWriteSlots 里按
       「能装下这一片的最小槽」做。 */
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    if (disk->Queue.WriteSlotPayloadBytes < writePayloadBytes) {
        disk->Queue.WriteSlotPayloadBytes = writePayloadBytes;
    }

    InsertTailList(&disk->Queue.PostedWriteSlots, &postedSlot->Link);
    disk->Queue.PostedWriteSlotCount++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskTickProgress(extension);
    DiskDrainWriteSlots(DeviceExtension, (UCHAR)slotDescriptor->TargetId);
    return STATUS_PENDING;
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
    PYUME_POSTED_SLOT removedSlot;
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
    removedSlot = NULL;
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
    /* 写槽现在以批的形式投递，批身份同样是提交时的 TxId。批在表里就按批取消，
       表里没有再看旧式单槽，两条路径都保持可用。批里还有 payload 在写时只打
       取消标记，由最后一个写完的排水调用收摊，不能在这里完成它。 */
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
    } else {
        removedSlot = DiskRemovePostedSlotByIdLocked(
            &disk->Queue.PostedWriteSlots,
            cancelSlot->SlotId);
        if (removedSlot != NULL) {
            disk->Queue.PostedWriteSlotCount--;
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

    if (removedSlot == NULL) {
        return STATUS_NOT_FOUND;
    }

    DiskCompleteSlot(DeviceExtension, &removedSlot->Owner, STATUS_CANCELLED);
    DiskFree(removedSlot);
    DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}
