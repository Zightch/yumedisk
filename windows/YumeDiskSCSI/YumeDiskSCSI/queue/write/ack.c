/*++
    queue/write/ack.c - WRITE_BATCH：先结算 ack range，再登记本批写槽。

    ack 只在锁内确认“这是该 range 的第一次成功结算”，锁外做 DIRECT 拷贝；
    重复 / 过期 / 越界 ack 在锁内被拒绝。单项失败只计入 AckFailureCount，
    不让整条控制命令失败。
--*/

#include "../../core/defs.h"

static
BOOLEAN
YdBitTest(
    _In_ const UCHAR *Bitmap,
    _In_ ULONG Index)
{
    return (BOOLEAN)((Bitmap[Index >> 3] & (UCHAR)(1u << (Index & 7u))) != 0);
}

static
VOID
YdBitSet(
    _Inout_ UCHAR *Bitmap,
    _In_ ULONG Index)
{
    Bitmap[Index >> 3] |= (UCHAR)(1u << (Index & 7u));
}

/* 离开 PendingWrites 的唯一出口。条件必须和 YdWriteCanCompleteLocked 的
   完成条件对齐：全部片段已发出、ack 齐全（或已经失败）、且没有锁外拷贝在飞。
   “在队列里”与“这笔写还没落地”是同一个事实 —— flush / 弹出 / reset 的排空
   谓词只扫这个队列，先摘链后拷贝会把还没进介质的写报成已排空。 */
static
VOID
YdWriteSettleQueueLocked(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_WRITE_JOB *Job)
{
    if (!Job->Queued || (Job->DirectCopiesPending != 0)) {
        return;
    }

    if (NT_SUCCESS(Job->FinalStatus)) {
        if ((Job->TotalSeq == 0) ||
            (Job->NextIssueSeq < Job->TotalSeq) ||
            (Job->AckedCount < Job->TotalSeq)) {
            return;
        }
    }

    RemoveEntryList(&Job->Link);
    Job->Queued = FALSE;
    if (Target->Data.Writes > 0) {
        Target->Data.Writes--;
    }
}

static
NTSTATUS
YdSettleWriteAck(
    _Inout_ YD_TARGET *Target,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Ack,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    YD_WRITE_JOB *job = NULL;
    YD_WRITE_JOB *copyJob = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;
    ULONG end;
    BOOLEAN direct = FALSE;
    BOOLEAN leftPending = FALSE;
    BOOLEAN copiesIdle = FALSE;
    ULONG64 sourceVa = 0;
    ULONG64 mediaVa = 0;
    ULONG copyLength = 0;

    if ((Ack->EventId == 0) || (Ack->SeqCount == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Ack->SeqBase > MAXULONG - Ack->SeqCount) {
        return STATUS_INVALID_PARAMETER;
    }

    end = Ack->SeqBase + Ack->SeqCount;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    for (entry = Target->Data.PendingWriteList.Flink;
         entry != &Target->Data.PendingWriteList;
         entry = entry->Flink) {

        YD_WRITE_JOB *candidate = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        if (candidate->Queued && (candidate->EventId == Ack->EventId)) {
            job = candidate;
            break;
        }
    }

    if (job == NULL) {
        /* Existed at or below the water mark but no longer resolves: the write
           was cancelled/removed. Report it per ack so the app discards its
           staging for the event. */
        status = (Ack->EventId <= Target->WriteEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE
            : STATUS_NOT_FOUND;
        KeReleaseSpinLock(&Target->Lock, oldIrql);
        return status;
    }

    if ((job->TotalSeq == 0) ||
        (end > job->TotalSeq) ||
        (end > job->NextIssueSeq)) {
        KeReleaseSpinLock(&Target->Lock, oldIrql);
        return STATUS_INVALID_PARAMETER;
    }

    for (index = Ack->SeqBase; index < end; index++) {
        if (YdBitTest(job->AckBitmap, index)) {
            KeReleaseSpinLock(&Target->Lock, oldIrql);
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (NT_SUCCESS(Ack->IoStatus)) {
        if ((Ack->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0) {
            if ((Ack->SourceVa == 0) ||
                (Ack->MediaVa == 0) ||
                (Ack->DataLength == 0) ||
                (Ack->DataLength > YD_DIRECT_COPY_MAX)) {
                KeReleaseSpinLock(&Target->Lock, oldIrql);
                return STATUS_INVALID_PARAMETER;
            }
            direct = TRUE;
            sourceVa = Ack->SourceVa;
            mediaVa = Ack->MediaVa;
            copyLength = Ack->DataLength;
        }

        for (index = Ack->SeqBase; index < end; index++) {
            YdBitSet(job->AckBitmap, index);
        }
        job->AckedCount += Ack->SeqCount;

        if (direct) {
            job->DirectCopiesPending++;
            Target->Data.Copies++;
        }

        /* 所有片都已发出去、且 ack 齐全：请求可以离开 PendingWrites。
           DIRECT 的摘链要等锁外拷贝回来之后（见下），否则 flush 会把还没
           进介质的写当成已排空。 */
        YdWriteSettleQueueLocked(Target, job);
    } else {
        /* 失败 ack：记最终状态，离开 PendingWrites；仍有锁外副本时由它收尾。 */
        if (NT_SUCCESS(job->FinalStatus)) {
            job->FinalStatus = Ack->IoStatus;
        }
        YdWriteSettleQueueLocked(Target, job);
    }

    YdWriteMaybeCompleteLocked(Target, job, DoneJobs);

    if (direct) {
        copyJob = job;
    }

    leftPending = !job->Queued;

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    /* 请求离开 PendingWriteList：flush 的水位谓词已经改变。 */
    if (leftPending) {
        YdStateSignalProgress(Target);
    }

    if (copyJob == NULL) {
        return status;
    }

    __try {
        RtlCopyMemory((PVOID)(ULONG_PTR)mediaVa, (PVOID)(ULONG_PTR)sourceVa, copyLength);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        /* 地址失效只改变这条 range 的返回状态；位图已经记入。 */
        status = STATUS_INVALID_USER_BUFFER;
    }

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if (!NT_SUCCESS(status) && NT_SUCCESS(copyJob->FinalStatus)) {
        /* 锁外拷贝失败：seq 位图已经记入，但数据没有进介质。整笔写必须改判
           失败，否则完成条件会按“全部 seq 已 ack”把 SRB 成功完成。 */
        copyJob->FinalStatus = status;
    }

    if (copyJob->DirectCopiesPending > 0) {
        copyJob->DirectCopiesPending--;
    }
    if (Target->Data.Copies > 0) {
        Target->Data.Copies--;
    }
    /* 拷贝已落地，这笔写这时才算离开 PendingWrites。 */
    YdWriteSettleQueueLocked(Target, copyJob);
    YdWriteMaybeCompleteLocked(Target, copyJob, DoneJobs);

    leftPending = !copyJob->Queued;
    copiesIdle = (Target->Data.Copies == 0);

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    /* DIRECT 拷贝归零是 reset 屏障谓词的一部分；拷贝落地也可能顺带把请求
       移出 PendingWriteList。 */
    if (leftPending || copiesIdle) {
        YdStateSignalProgress(Target);
    }

    YdDataMaybeTerminate(Target);

    return status;
}

NTSTATUS
YdWriteBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    PYUMEDISK_WRITE_BATCH request;
    PYUMEDISK_WRITE_ACK_RANGE acks;
    YD_TARGET *target;
    YD_WRITE_BATCH *posted;
    NTSTATUS status;
    ULONG payloadLength = 0;
    ULONG expected;
    ULONG index;
    ULONG failures = 0;
    UINT64 goneBitmap = 0ull;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    KIRQL oldIrql;
    LIST_ENTRY doneJobs;
    LIST_ENTRY doneBatches;

    InitializeListHead(&doneJobs);
    InitializeListHead(&doneBatches);

    status = YdValidateHeader(Message, MessageSize, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (payloadLength < sizeof(YUMEDISK_WRITE_BATCH)) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((YUMEDISK_MESSAGE_BASE_SIZE + payloadLength) > MessageSize) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Message->Header.TargetId > YD_MAX_USABLE_TARGET) {
        return STATUS_INVALID_PARAMETER;
    }
    target = &Adapter->Targets[Message->Header.TargetId];

    request = (PYUMEDISK_WRITE_BATCH)Message->Payload;

    YD_TRACE_ARG2("WB:sub", request->SlotCount, request->AckCount);

    if ((request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS)) {
        return STATUS_INVALID_PARAMETER;
    }

    expected = (ULONG)(sizeof(YUMEDISK_WRITE_BATCH) +
                       ((SIZE_T)request->AckCount * sizeof(YUMEDISK_WRITE_ACK_RANGE)));
    if (payloadLength < expected) {
        return STATUS_INVALID_PARAMETER;
    }

    if (request->KernelVa == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    acks = (PYUMEDISK_WRITE_ACK_RANGE)((PUCHAR)request + sizeof(YUMEDISK_WRITE_BATCH));

    for (index = 0; index < request->AckCount; index++) {
        NTSTATUS ackStatus = YdSettleWriteAck(target, &acks[index], &doneJobs);

        if (ackStatus == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            if (index < YUMEDISK_WRITE_BATCH_MAX_ACKS) {
                goneBitmap |= (1ull << index);
            }
        } else if (!NT_SUCCESS(ackStatus)) {
            failures++;
            if (NT_SUCCESS(firstFailure)) {
                firstFailure = ackStatus;
            }
        }
    }

    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&target->Lock, &oldIrql);
        entry = target->Data.PostedWriteBatches.Flink;
        while (entry != &target->Data.PostedWriteBatches) {
            YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
            PLIST_ENTRY next = entry->Flink;

            /* 冲刷消息没有自己的新批：只请求在飞批收口。ResultStatus 与 ack
               失败字段归批自己所有 —— CancelSlot / 拆除可能已经把它们置为
               STATUS_CANCELLED 或记下了该批提交时的失败，这里不得覆盖，
               retire 也用批自己的 ResultStatus。 */
            if (batch->InFlight != 0) {
                batch->FlushRequested = TRUE;
            } else {
                /* 锁外没有正在落地的片段了：无论填没填过，都按请求收口。
                   之前要求 NextSlot > 0 才收，导致"一格都没填"的批永远挂在
                   PostedWriteBatches 里，应用那边上下文一直 Active，不再投新批，
                   后续写就永远等不到槽。 */
                RemoveEntryList(&batch->Link);
                batch->Retired = TRUE;
                batch->ResultFilled = batch->NextSlot;
                batch->ResultPending = (batch->PendingAtFull != 0u)
                    ? batch->PendingAtFull
                    : target->Data.Writes;
                InsertTailList(&doneBatches, &batch->Link);
            }
            entry = next;
        }
        KeReleaseSpinLock(&target->Lock, oldIrql);

        YdWriteCompleteBatches(&doneBatches);
        YdWriteCompleteJobs(&doneJobs);
        return STATUS_SUCCESS;
    }

    {
        ULONG payloadCapacity;
        ULONG64 needed;

        if (Message->Header.TxId == 0) {
            YdWriteCompleteJobs(&doneJobs);
            return STATUS_INVALID_PARAMETER;
        }
        if (request->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
            YdWriteCompleteJobs(&doneJobs);
            return STATUS_BUFFER_TOO_SMALL;
        }

        payloadCapacity = YdRoundDownSector(
            request->SlotCapacity - (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
            target->SectorSize);
        if (payloadCapacity == 0) {
            YdWriteCompleteJobs(&doneJobs);
            return STATUS_BUFFER_TOO_SMALL;
        }

        needed = (ULONG64)YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
                 ((ULONG64)request->SlotCount * request->SlotCapacity);
        if (needed > request->Capacity) {
            YdWriteCompleteJobs(&doneJobs);
            return STATUS_BUFFER_TOO_SMALL;
        }
    }

    posted = (YD_WRITE_BATCH *)YdAlloc(sizeof(YD_WRITE_BATCH), YD_TAG_WBATCH);
    if (posted == NULL) {
        YdWriteCompleteJobs(&doneJobs);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(posted, sizeof(*posted));

    posted->Target = target;
    posted->BatchId = Message->Header.TxId;
    posted->ResultVa = request->KernelVa;
    posted->Capacity = request->Capacity;
    posted->SlotCount = request->SlotCount;
    posted->SlotCapacity = request->SlotCapacity;
    posted->PayloadCapacity = YdRoundDownSector(
        request->SlotCapacity - (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
        target->SectorSize);
    posted->NextSlot = 0;
    posted->InFlight = 0;
    posted->GroupId = request->GroupId;
    posted->CompletionContext = CompletionContext;
    posted->Token = Token;
    posted->CompletionRoutine = CompletionRoutine;
    posted->AckFailureCount = failures;
    posted->AckFailureStatus = firstFailure;
    posted->AckGoneBitmap = goneBitmap;
    posted->ResultStatus = STATUS_SUCCESS;
    posted->Retired = FALSE;

    KeAcquireSpinLock(&target->Lock, &oldIrql);

    if ((target->Lifecycle != YdLifecycleReady) || !target->Configured) {
        KeReleaseSpinLock(&target->Lock, oldIrql);
        YdFree(posted);
        YdWriteCompleteJobs(&doneJobs);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    InsertTailList(&target->Data.PostedWriteBatches, &posted->Link);
    KeReleaseSpinLock(&target->Lock, oldIrql);

    YdWriteDrain(target, &doneBatches, &doneJobs);
    YdWriteCompleteBatches(&doneBatches);
    YdWriteCompleteJobs(&doneJobs);

    return STATUS_PENDING;
}
