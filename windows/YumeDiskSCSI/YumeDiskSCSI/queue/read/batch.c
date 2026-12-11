/*++
    queue/read/batch.c - READ_BATCH：先结算上一批 ack，再投本批读槽。

    完成（填满 / 冲刷 / 取消 / 拆除）与 ack 结算都只 retire 批的 owner；
    结果头在完成回调之前写进 KernelVa（契约 §6.1）。
--*/

#include "../../core/defs.h"

static
VOID
YdReadBatchComplete(
    _Inout_ YD_READ_BATCH *Batch)
{
    PYUMEDISK_READ_BATCH_RESULT result;

    result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)Batch->ResultVa;

    result->EventCount = Batch->ResultEventCount |
                         (Batch->ResultIdle ? YD_READ_IDLE_FLAG : 0u);
    result->AckFailureCount = Batch->AckFailureCount;
    result->AckFailureStatus = Batch->AckFailureStatus;
    result->AckGoneBitmap = Batch->AckGoneBitmap;
    result->PendingReadCount = Batch->ResultPending;

    if (Batch->CompletionRoutine != 0) {
        PYUMEDISK_CONTROL_COMPLETE_ROUTINE routine =
            (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)Batch->CompletionRoutine;
        routine(Batch->CompletionContext, Batch->Token, Batch->ResultStatus);
    }

    YdFree(Batch);
}

VOID
YdReadCompleteRetired(
    _Inout_ PLIST_ENTRY Completed)
{
    while (!IsListEmpty(Completed)) {
        PLIST_ENTRY entry = RemoveHeadList(Completed);
        YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);
        YdReadBatchComplete(batch);
    }
}

static
YD_READ_FRAGMENT *
YdFindIssuedFragmentLocked(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG64 EventId)
{
    PLIST_ENTRY entry;

    for (entry = Target->Data.PendingReadList.Flink;
         entry != &Target->Data.PendingReadList;
         entry = entry->Flink) {

        YD_READ_FRAGMENT *fragment = CONTAINING_RECORD(entry, YD_READ_FRAGMENT, Link);

        if (fragment->Issued && !fragment->Settled && (fragment->EventId == EventId)) {
            return fragment;
        }
    }

    return NULL;
}

/* 结算一条读 ack。返回该 ack 的结果；失败只影响这条读。 */
static
NTSTATUS
YdSettleReadAck(
    _Inout_ YD_TARGET *Target,
    _In_ const YUMEDISK_READ_BATCH_ACK *Ack,
    _In_ ULONG SlotCount,
    _In_ ULONG Capacity,
    _In_ ULONG64 KernelVa,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    YD_READ_FRAGMENT *fragment;
    YD_READ_JOB *job = NULL;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG64 payloadAddress = 0;
    ULONG fragmentLength = 0;
    PUCHAR destination = NULL;
    ULONG lowerBound;

    if (Ack->EventId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if ((Ack->DataLength != 0) && (Ack->PayloadVa == 0)) {
        lowerBound = YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                     (SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
        if ((Ack->PayloadOffset < lowerBound) ||
            (Ack->PayloadOffset > Capacity) ||
            (Ack->DataLength > Capacity - Ack->PayloadOffset)) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    fragment = YdFindIssuedFragmentLocked(Target, Ack->EventId);
    if (fragment == NULL) {
        /* Existed at or below the water mark but no longer resolves: the read
           was cancelled/removed. Report it per ack so the app can roll back. */
        status = (Ack->EventId <= Target->ReadEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE
            : STATUS_NOT_FOUND;
        KeReleaseSpinLock(&Target->Lock, oldIrql);
        return status;
    }

    job = fragment->Owner;
    fragmentLength = fragment->DataLength;
    destination = (PUCHAR)fragment->Owner->Srb->DataBuffer + fragment->ByteOffset;
    /* 锁外载荷拷贝也是这笔 job 的持有者：拷贝结束前不能完成 SRB，
       否则拆除 sweep 会在拷贝途中释放 job 并把 SRB 还给端口。 */
    job->Copies++;

    if (NT_SUCCESS(Ack->IoStatus)) {
        if (Ack->DataLength != fragmentLength) {
            status = STATUS_INVALID_PARAMETER;
        } else if ((fragmentLength != 0) &&
                   (Ack->PayloadVa == 0) &&
                   (KernelVa == 0)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            payloadAddress = (Ack->PayloadVa != 0)
                                 ? Ack->PayloadVa
                                 : (KernelVa + Ack->PayloadOffset);
        }
    } else {
        status = Ack->IoStatus;
    }

    fragment->Settled = TRUE;
    RemoveEntryList(&fragment->Link);
    if (Target->Data.Reads > 0) {
        Target->Data.Reads--;
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (NT_SUCCESS(status) && (fragmentLength != 0) && (destination != NULL)) {
        __try {
            RtlCopyMemory(destination, (PVOID)(ULONG_PTR)payloadAddress, fragmentLength);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            status = STATUS_INVALID_USER_BUFFER;
        }
    }

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if (job->Copies > 0) {
        job->Copies--;
    }

    if (!NT_SUCCESS(status)) {
        YdReadFailJob(Target, job, status);
    }

    job->Outstanding--;
    if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
        job->Done = TRUE;
        InsertTailList(DoneJobs, &job->DoneLink);
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    return status;
}

NTSTATUS
YdReadBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    PYUMEDISK_READ_BATCH request;
    PYUMEDISK_READ_BATCH_ACK acks;
    YD_TARGET *target;
    YD_READ_BATCH *posted;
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

    if (payloadLength < sizeof(YUMEDISK_READ_BATCH)) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((YUMEDISK_MESSAGE_BASE_SIZE + payloadLength) > MessageSize) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Message->Header.TargetId > YD_MAX_USABLE_TARGET) {
        return STATUS_INVALID_PARAMETER;
    }
    target = &Adapter->Targets[Message->Header.TargetId];

    request = (PYUMEDISK_READ_BATCH)Message->Payload;

    YD_TRACE_ARG2("RB:sub", request->SlotCount, request->AckCount);

    if ((request->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return STATUS_INVALID_PARAMETER;
    }

    expected = (ULONG)(sizeof(YUMEDISK_READ_BATCH) +
                       ((SIZE_T)request->AckCount * sizeof(YUMEDISK_READ_BATCH_ACK)));
    if (payloadLength < expected) {
        return STATUS_INVALID_PARAMETER;
    }

    if (request->KernelVa == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if (request->SlotCount > 0) {
        ULONG64 needed;

        if (Message->Header.TxId == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        needed = (ULONG64)YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                 ((ULONG64)request->SlotCount * sizeof(YUMEDISK_READ_SLOT_EVENT));
        if (needed > request->Capacity) {
            return STATUS_BUFFER_TOO_SMALL;
        }
    }

    acks = (PYUMEDISK_READ_BATCH_ACK)((PUCHAR)request + sizeof(YUMEDISK_READ_BATCH));
    for (index = 0; index < request->AckCount; index++) {
        NTSTATUS ackStatus = YdSettleReadAck(target,
                                             &acks[index],
                                             request->SlotCount,
                                             request->Capacity,
                                             request->KernelVa,
                                             &doneJobs);
        if (ackStatus == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            if (index < YUMEDISK_READ_BATCH_MAX_ACKS) {
                goneBitmap |= (1ull << index);
            }
        } else if (!NT_SUCCESS(ackStatus)) {
            failures++;
            if (NT_SUCCESS(firstFailure)) {
                firstFailure = ackStatus;
            }
        }
    }

    /* 先结算、再投新槽：旧载荷被读走之后才会被新槽覆盖。 */
    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&target->Lock, &oldIrql);
        entry = target->Data.PostedReadBatches.Flink;
        while (entry != &target->Data.PostedReadBatches) {
            YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);
            PLIST_ENTRY next = entry->Flink;

            if (batch->NextSlot > 0) {
                RemoveEntryList(&batch->Link);
                batch->Retired = TRUE;
                batch->ResultIdle = FALSE;
                batch->ResultEventCount = batch->NextSlot;
                batch->ResultPending = 0;
                batch->ResultStatus = STATUS_SUCCESS;
                batch->AckFailureCount = failures;
                batch->AckFailureStatus = firstFailure;
                batch->AckGoneBitmap = goneBitmap;
                InsertTailList(&doneBatches, &batch->Link);
            }
            entry = next;
        }
        KeReleaseSpinLock(&target->Lock, oldIrql);

        YdReadCompleteRetired(&doneBatches);
        YdReadCompleteJobs(&doneJobs);
        YD_TRACE_ARG2("RB:ackonly", request->AckCount, failures);
        return STATUS_SUCCESS;
    }

    posted = (YD_READ_BATCH *)YdAlloc(sizeof(YD_READ_BATCH), YD_TAG_RBATCH);
    if (posted == NULL) {
        YdReadCompleteJobs(&doneJobs);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(posted, sizeof(*posted));
    posted->Target = target;
    posted->BatchId = Message->Header.TxId;
    posted->ResultVa = request->KernelVa;
    posted->Capacity = request->Capacity;
    posted->SlotCount = request->SlotCount;
    posted->NextSlot = 0;
    posted->GroupId = request->GroupId;
    posted->CompletionContext = CompletionContext;
    posted->Token = Token;
    posted->CompletionRoutine = CompletionRoutine;
    posted->AckFailureCount = failures;
    posted->AckFailureStatus = firstFailure;
    posted->AckGoneBitmap = goneBitmap;
    posted->Retired = FALSE;

    status = STATUS_PENDING;

    KeAcquireSpinLock(&target->Lock, &oldIrql);

    if ((target->Lifecycle != YdLifecycleReady) || !target->Configured) {
        KeReleaseSpinLock(&target->Lock, oldIrql);
        YdFree(posted);
        YdReadCompleteJobs(&doneJobs);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    InsertTailList(&target->Data.PostedReadBatches, &posted->Link);
    (VOID)YdReadFillLocked(target, &doneBatches);

    YD_TRACE_ARG2("RB:fill", posted->NextSlot, target->Data.UnissuedReads);

    if (!posted->Retired && (posted->NextSlot > 0) &&
        (target->Data.UnissuedReads == 0)) {
        /* 队列见底且这批已经带着事件：立即交回，应用不必等自己的冲刷
           窗口（10 ms 起）。空批（NextSlot == 0）留在投递表里继续等读：
           完成它只会让应用立刻重投一副同样是空的批，形成 IOCTL 空转。
           只收这一副，统一冲刷会把别的 worker 半满的批一起收掉。 */
        RemoveEntryList(&posted->Link);
        posted->Retired = TRUE;
        posted->ResultIdle = TRUE;
        posted->ResultEventCount = posted->NextSlot;
        posted->ResultPending = 0;
        posted->ResultStatus = STATUS_SUCCESS;
        InsertTailList(&doneBatches, &posted->Link);
    }

    KeReleaseSpinLock(&target->Lock, oldIrql);

    YdReadCompleteRetired(&doneBatches);
    YdReadCompleteJobs(&doneJobs);

    return status;
}

BOOLEAN
YdReadCancelBatch(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    LIST_ENTRY done;
    BOOLEAN found = FALSE;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    for (entry = Target->Data.PostedReadBatches.Flink;
         entry != &Target->Data.PostedReadBatches;
         entry = entry->Flink) {

        YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);

        if (batch->BatchId == BatchId) {
            RemoveEntryList(&batch->Link);
            batch->Retired = TRUE;
            batch->ResultIdle = FALSE;
            batch->ResultEventCount = batch->NextSlot;
            batch->ResultPending = 0;
            batch->ResultStatus = Status;
            InsertTailList(&done, &batch->Link);
            found = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdReadCompleteRetired(&done);
    return found;
}
