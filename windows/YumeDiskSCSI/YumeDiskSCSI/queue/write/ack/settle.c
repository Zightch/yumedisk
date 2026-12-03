#include "..\\internal.h"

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
    NTSTATUS probeStatus;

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
       第一次结算；重复 ACK 只返回错误，不会再拷一次。
       SourceVa/MediaVa 是提交进程的用户态地址（直连端点就在该进程线程上），
       先 Probe 再记账：无效缓冲不进入 ack 状态机，避免把一次坏指针记成已
       ack 的写。 */
    copyDirect = ((Range->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0u &&
        NT_SUCCESS(Range->IoStatus));
    if (copyDirect) {
        if (Range->SourceVa == 0ull ||
            Range->MediaVa == 0ull ||
            Range->DataLength == 0u ||
            Range->DataLength > YUMEDISK_SCSI_MAX_TRANSFER_BYTES) {
            return STATUS_INVALID_PARAMETER;
        }

        probeStatus = DiskProbeUserRange(
            (PVOID)(ULONG_PTR)Range->SourceVa,
            (SIZE_T)Range->DataLength,
            FALSE);
        if (!NT_SUCCESS(probeStatus)) {
            return probeStatus;
        }
        probeStatus = DiskProbeUserRange(
            (PVOID)(ULONG_PTR)Range->MediaVa,
            (SIZE_T)Range->DataLength,
            TRUE);
        if (!NT_SUCCESS(probeStatus)) {
            return probeStatus;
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
        NTSTATUS copyStatus;

        /* Probe 之后宿主仍可能撤销这段映射：真正的拷贝包在 __try 里，异常
           按 STATUS_INVALID_USER_BUFFER 上报，不把内核打到蓝屏。记账顺序
           不变：这一 range 已经按第一次结算记进 ack 位图，失败只改变返回
           给应用的 range 状态。 */
        copyStatus = STATUS_SUCCESS;
        __try {
            RtlCopyMemory(
                (PVOID)(ULONG_PTR)Range->MediaVa,
                (const VOID*)(ULONG_PTR)Range->SourceVa,
                (SIZE_T)Range->DataLength);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            copyStatus = STATUS_INVALID_USER_BUFFER;
        }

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

        if (!NT_SUCCESS(copyStatus)) {
            rangeStatus = copyStatus;
        }
    }

    if (completedRequest != NULL) {
        InsertTailList(DeferredWriteCompletions, &completedRequest->Link);
    }

    return rangeStatus;
}

/* 结算一副写批捎带的 ACK：逐条结算，汇总第一条失败状态和失败条数，再把
   延迟链上的请求统一完成。顺序与读批一致：先结 ACK，再投新槽。 */
VOID
DiskSettleWriteAckList(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ const YUMEDISK_WRITE_ACK_RANGE* Ranges,
    _In_ ULONG RangeCount,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result
)
{
    LIST_ENTRY deferredWriteCompletions;
    ULONG rangeIndex;
    UINT32 failureCount;
    LONG failureStatus;

    failureCount = 0u;
    failureStatus = 0;

    InitializeListHead(&deferredWriteCompletions);
    for (rangeIndex = 0u; rangeIndex < RangeCount; ++rangeIndex) {
        NTSTATUS rangeStatus;

        rangeStatus = DiskSettleWriteAckRange(
            Extension,
            Disk,
            &Ranges[rangeIndex],
            &deferredWriteCompletions);
        if (!NT_SUCCESS(rangeStatus)) {
            if (failureCount == 0u) {
                failureStatus = rangeStatus;
            }
            failureCount += 1u;
        }
    }
    DiskCompleteDeferredWriteCompletions(Extension, &deferredWriteCompletions);

    Result->AckFailureCount = failureCount;
    Result->AckFailureStatus = failureStatus;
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
