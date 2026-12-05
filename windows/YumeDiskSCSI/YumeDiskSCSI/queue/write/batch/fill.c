#include "..\\internal.h"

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

        seq = request->NextIssueSeq++;
        if (batch->NextSlot >= batch->SlotCount) {
            batch->PendingAtFull = queue->PendingWriteCount;
        }

        /* 从这里到 payload 写完，排水片段在锁外读 request->Srb->DataBuffer。
           同一临界区内先拿一份引用并记 DrainFragments：reset / 拆除即使把
           请求从 PendingWrites 摘走，也只能归还队列所有权引用，必须等这个
           片段落地后才允许完成 SRB。 */
        InterlockedIncrement(&request->ReferenceCount);
        request->DrainFragments++;

        RtlZeroMemory(&batchSlot, sizeof(batchSlot));
        batchSlot.KernelVa = batch->ResultVa +
            YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
            ((UINT64)slotIndex * (UINT64)batch->SlotCapacity);
        batchSlot.Capacity = batch->SlotCapacity;
        batchSlot.TargetId = TargetId;
        KeReleaseSpinLock(&queue->WriteQueueLock, oldIrql);

        {
            BOOLEAN complete;
            BOOLEAN completeRequest;
            ULONG filledAfter;
            NTSTATUS completeStatus;
            NTSTATUS payloadStatus;

            /* 写槽失败（包括提交者缓冲在写的时候失效）由驱动自己收口：
               payload 写函数已经先把槽头清零，应用会跳过这个空槽；但请求
               本身不能留在这里——它的 NextIssueSeq 已经前进，AckedCount 永远
               到不了 TotalSeq，等一个永远凑不齐的 ack 会让同盘的 flush 每次
               拖满预算。下面在队列锁内把它按确定错误摘出并完成。 */
            payloadStatus = DiskWriteWriteSlotPayload(
                request->Srb->DataBuffer,
                request->EventId,
                request->BaseLba,
                request->TotalBytes,
                request->PayloadBytes,
                request->TotalSeq,
                seq,
                disk->SectorSize,
                &batchSlot);

            complete = FALSE;
            completeRequest = FALSE;
            filledAfter = 0;
            completeStatus = STATUS_SUCCESS;

            KeAcquireSpinLock(&queue->WriteQueueLock, &oldIrql);
            batch->InFlight--;
            request->DrainFragments--;
            if (!NT_SUCCESS(payloadStatus) && request->Queued) {
                /* 驱动自己的投递失败，当场给结果：写 FinalStatus、摘出
                   PendingWrites、清 Queued。之后的完成规则不变——还有拷贝
                   或排水片段持有时由最后一个持有者按这个状态完成 SRB。 */
                request->FinalStatus = payloadStatus;
                RemoveEntryList(&request->Link);
                InterlockedExchange(&request->Queued, FALSE);
                queue->PendingWriteCount--;
                DiskResetWriteSlotShapeLocked(queue);
                DiskSignalFlushProgress(extension);
            }
            /* 满批、被冲刷、被取消，三者任一成立且没有在写的槽，就在这里收摊。
               NextSlot 只增不减，所以此刻的 NextSlot 就是批里连续有效的槽数。 */
            if ((batch->InFlight == 0) &&
                ((batch->NextSlot >= batch->SlotCount) ||
                 batch->FlushRequested ||
                 batch->CancelRequested)) {
                RemoveEntryList(&batch->Link);
                filledAfter = batch->NextSlot;
                pendingAfter = (batch->PendingAtFull != 0)
                    ? batch->PendingAtFull
                    : queue->PendingWriteCount;
                if (batch->CancelRequested) {
                    completeStatus = STATUS_CANCELLED;
                }
                complete = TRUE;
            }
            /* 请求已被 reset / 拆除摘走，且没有别的拷贝或片段仍在使用它：
               最后一个排水片段负责完成 SRB。否则只归还本片段自己的引用，
               完成权留给还在跑的最后一个持有者。 */
            if ((request->DrainFragments == 0) &&
                !request->Queued &&
                (request->DirectCopiesPending == 0)) {
                completeRequest = TRUE;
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

            if (completeRequest) {
                DiskCompleteWriteRequest(DeviceExtension, request);
            } else {
                DiskReleaseWriteRequest(request);
            }
        }
    }
}
