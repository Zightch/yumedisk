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
       owner request completes once with however many events it had filled.

       已经发出去的槽归属固定：批的 owner 在这里收回，槽对应的读请求
       （PendingReads 里的 SlotIssued 项）仍归应用，由它随后的 READ_BATCH
       ack 结算——驱动按 EventId 反查请求，请求不随批一起摘除。应用的契约
       因此是：取消之后这块输出缓冲在最后一条 ack 之前不得复用（ack 可以
       用 PayloadVa 指向别处，也可以按 PayloadOffset 落回这块缓冲）。
       remove / close sweep 是这些请求的另一个确定出口。 */
    if (cancelSlot->SlotType == YumeDiskSlotTypeRead) {
        KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
        removedBatch = DiskRemoveReadBatchByIdLocked(
            &disk->Queue.PostedReadBatches,
            cancelSlot->SlotId);
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

        if (removedBatch == NULL) {
            return STATUS_NOT_FOUND;
        }

        {
            PYUMEDISK_READ_BATCH_RESULT result;
            NTSTATUS resultStatus;

            /* 结果头写在应用输出缓冲里，直连端点上那是提交进程的用户
               地址：失效按缓冲错误完成，不让缺页进蓝屏。 */
            resultStatus = STATUS_CANCELLED;
            result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)removedBatch->ResultVa;
            __try {
                result->EventCount = removedBatch->NextSlot;
                result->PendingReadCount = 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                resultStatus = STATUS_INVALID_USER_BUFFER;
            }
            DiskCompleteSlot(DeviceExtension, &removedBatch->Owner, resultStatus);
        }
        DiskFree(removedBatch);
        DiskInitMessageStatus(Message, YumeDiskCommandCancelSlot, STATUS_SUCCESS, 0);
        return STATUS_SUCCESS;
    }

    if (cancelSlot->SlotType != YumeDiskSlotTypeWrite) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 写槽只以批的形式投递，批身份是提交时的 TxId。批里还有 payload 在写时
       只打取消标记，由最后一个写完的排水调用收摊，不能在这里完成它。

       已经发出去的写槽归属同样固定：批的 owner 在这里收回，槽对应的写请求
       留在 PendingWrites 里，由应用随后的 WRITE_BATCH ack 按 EventId 结算；
       取消不摘请求，也不替它们伪造 ack。remove / close sweep 是这些请求的
       另一个确定出口。 */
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
