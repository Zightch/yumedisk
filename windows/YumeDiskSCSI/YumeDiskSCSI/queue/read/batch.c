/*++
    queue/read/batch.c - READ_BATCH：先结算上一批 ack，再投本批读槽。

    页路径：批仍然受理，但不填槽、不报错，按 idle 返回。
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
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 EventId)
{
    PLIST_ENTRY entry;

    for (entry = Unit->PendingReadList.Flink;
         entry != &Unit->PendingReadList;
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
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_READ_BATCH_ACK *Ack,
    _In_ ULONG SlotCount,
    _In_ ULONG Capacity,
    _In_ ULONG64 KernelVa,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    YD_READ_FRAGMENT *fragment;
    YD_READ_JOB *job;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG64 payloadAddress = 0;
    ULONG fragmentLength;
    PUCHAR destination;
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

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    fragment = YdFindIssuedFragmentLocked(Unit, Ack->EventId);
    if (fragment == NULL) {
        status = (Ack->EventId <= Unit->ReadEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE
            : STATUS_NOT_FOUND;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return status;
    }

    job = fragment->Owner;
    fragmentLength = fragment->DataLength;
    destination = (PUCHAR)fragment->Owner->Srb->DataBuffer + fragment->ByteOffset;

    job->Copies++;
    Unit->ReadCopies++;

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
    if (Unit->Reads > 0) {
        Unit->Reads--;
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (NT_SUCCESS(status) && (fragmentLength != 0) && (destination != NULL)) {
        __try {
            RtlCopyMemory(destination,
                          (PVOID)(ULONG_PTR)payloadAddress,
                          fragmentLength);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            status = STATUS_INVALID_USER_BUFFER;
        }
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (job->Copies > 0) {
        job->Copies--;
    }
    if (Unit->ReadCopies > 0) {
        Unit->ReadCopies--;
    }

    if (!NT_SUCCESS(status)) {
        YdReadFailJob(Unit, job, status);
    }

    job->Outstanding--;
    if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
        job->Done = TRUE;
        InsertTailList(DoneJobs, &job->DoneLink);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdUnitSignalProgress(Unit);

    return status;
}

/* 页路径：不填槽、不结算 ack，结果按 idle 返回。 */
static
NTSTATUS
YdReadBatchIdle(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_READ_BATCH *Request)
{
    PYUMEDISK_READ_BATCH_RESULT result;
    KIRQL oldIrql;
    BOOLEAN ready;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    ready = (Unit->State == YdUnitReady) &&
            Unit->MediaPresent &&
            (Unit->Mode == YdPathPage);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!ready) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)Request->KernelVa;
    result->EventCount = YD_READ_IDLE_FLAG;
    result->AckFailureCount = 0;
    result->AckFailureStatus = 0;
    result->PendingReadCount = 0;
    result->AckGoneBitmap = 0;

    return STATUS_SUCCESS;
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
    YD_UNIT *unit;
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
    BOOLEAN page;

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
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    unit = &Adapter->Unit;
    request = (PYUMEDISK_READ_BATCH)Message->Payload;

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
    if (request->Capacity < (ULONG)sizeof(YUMEDISK_READ_BATCH_RESULT)) {
        return STATUS_BUFFER_TOO_SMALL;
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

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    page = (unit->Mode == YdPathPage);
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (page) {
        return YdReadBatchIdle(unit, request);
    }

    acks = (PYUMEDISK_READ_BATCH_ACK)((PUCHAR)request + sizeof(YUMEDISK_READ_BATCH));
    for (index = 0; index < request->AckCount; index++) {
        NTSTATUS ackStatus = YdSettleReadAck(unit,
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

    /* 先结算、再投新槽。SlotCount == 0 是冲刷：退休所有半满批。 */
    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        entry = unit->PostedReadBatches.Flink;
        while (entry != &unit->PostedReadBatches) {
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
        KeReleaseSpinLock(&unit->Lock, oldIrql);

        YdReadCompleteRetired(&doneBatches);
        YdReadCompleteJobs(&doneJobs);
        return STATUS_SUCCESS;
    }

    posted = (YD_READ_BATCH *)YdAlloc(sizeof(YD_READ_BATCH), YD_TAG_RBATCH);
    if (posted == NULL) {
        YdReadCompleteJobs(&doneJobs);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(posted, sizeof(*posted));
    posted->Unit = unit;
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

    KeAcquireSpinLock(&unit->Lock, &oldIrql);

    if ((unit->State != YdUnitReady) ||
        !unit->MediaPresent ||
        (unit->Mode != YdPathSlot)) {
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        YdFree(posted);
        YdReadCompleteJobs(&doneJobs);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    InsertTailList(&unit->PostedReadBatches, &posted->Link);
    (VOID)YdReadFillLocked(unit, &doneBatches);

    if (!posted->Retired && (posted->NextSlot > 0) &&
        (unit->UnissuedReads == 0)) {
        /* 队列见底且这批已经带着事件：立即交回。 */
        RemoveEntryList(&posted->Link);
        posted->Retired = TRUE;
        posted->ResultIdle = TRUE;
        posted->ResultEventCount = posted->NextSlot;
        posted->ResultPending = 0;
        posted->ResultStatus = STATUS_SUCCESS;
        InsertTailList(&doneBatches, &posted->Link);
    }

    KeReleaseSpinLock(&unit->Lock, oldIrql);

    YdReadCompleteRetired(&doneBatches);
    YdReadCompleteJobs(&doneJobs);

    return STATUS_PENDING;
}

BOOLEAN
YdReadCancelBatch(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    LIST_ENTRY done;
    BOOLEAN found = FALSE;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    for (entry = Unit->PostedReadBatches.Flink;
         entry != &Unit->PostedReadBatches;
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
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdReadCompleteRetired(&done);
    return found;
}
