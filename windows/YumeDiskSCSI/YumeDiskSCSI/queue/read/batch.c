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

/* 载荷偏移范围：ack 没带自己的地址时，载荷按 KernelVa + PayloadOffset 定位，
   必须落在本次投递的输出缓冲里，且不覆盖槽事件数组。只在这一条 ack 上判失败。 */
static
BOOLEAN
YdReadPayloadInRange(
    _In_ const YUMEDISK_READ_BATCH_ACK *Ack,
    _In_ ULONG SlotCount,
    _In_ ULONG Capacity)
{
    ULONG lowerBound;

    lowerBound = YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                 (SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
    return (Ack->PayloadOffset >= lowerBound) &&
           (Ack->PayloadOffset <= Capacity) &&
           (Ack->DataLength <= Capacity - Ack->PayloadOffset);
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
    NTSTATUS hostStatus = STATUS_SUCCESS;
    ULONG64 payloadAddress = 0;
    ULONG fragmentLength;
    PUCHAR destination;

    if (Ack->EventId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    /*
     * 先按 EventId 定位 fragment，再做载荷校验：校验失败属于这条读自己的
     * 失败，必须走下面的失败结算把它的 SRB 完成掉，不能只返回错误码。
     */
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

    if (NT_SUCCESS(Ack->IoStatus)) {
        if (Ack->DataLength != fragmentLength) {
            status = STATUS_INVALID_PARAMETER;
        } else if ((fragmentLength != 0) &&
                   (Ack->PayloadVa == 0) &&
                   (KernelVa == 0)) {
            status = STATUS_INVALID_PARAMETER;
        } else if ((fragmentLength != 0) &&
                   (Ack->PayloadVa == 0) &&
                   !YdReadPayloadInRange(Ack, SlotCount, Capacity)) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            payloadAddress = (Ack->PayloadVa != 0)
                                 ? Ack->PayloadVa
                                 : (KernelVa + Ack->PayloadOffset);
        }
    } else {
        /* 宿主自己的读失败：ack 照常结算，只把该事件判失败，不算协议拒绝。 */
        hostStatus = Ack->IoStatus;
    }

    fragment->Settled = TRUE;
    RemoveEntryList(&fragment->Link);

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (NT_SUCCESS(status) && NT_SUCCESS(hostStatus) &&
        (fragmentLength != 0) && (destination != NULL)) {
        __try {
            RtlCopyMemory(destination,
                          (PVOID)(ULONG_PTR)payloadAddress,
                          fragmentLength);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            /* 锁外拷贝异常同样只影响该事件的介质数据，不进入协议失败计数；
               宿主已经报错时保留它的真实 IoStatus。 */
            if (NT_SUCCESS(hostStatus)) {
                hostStatus = STATUS_INVALID_USER_BUFFER;
            }
        }
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (job->Copies > 0) {
        job->Copies--;
    }

    /*
     * 这一笔读失败：同 job 里还没发槽的兄弟一并按失败结算，已发槽的兄弟
     * 继续等各自的 ack。Reads 统计原始 SRB，只在最后一个 fragment 结算、
     * job 完成时递减，这里不动它。
     */
    if (!NT_SUCCESS(status) || !NT_SUCCESS(hostStatus)) {
        ULONG failStatus = !NT_SUCCESS(status) ? status : hostStatus;
        ULONG index;

        if (NT_SUCCESS(job->FirstStatus)) {
            job->FirstStatus = failStatus;
        }

        for (index = 0; index < job->FragmentCount; index++) {
            YD_READ_FRAGMENT *sibling = &job->Fragments[index];

            if (sibling->Settled || sibling->Issued) {
                continue;
            }

            sibling->Settled = TRUE;
            RemoveEntryList(&sibling->Link);
            if (Unit->UnissuedReads > 0) {
                Unit->UnissuedReads--;
            }
            job->Outstanding--;
        }
    }

    job->Outstanding--;
    if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
        YdReadJobDoneLocked(Unit, job, DoneJobs);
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

static
VOID
YdReadSettleAckList(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_READ_BATCH_ACK *Acks,
    _In_ ULONG AckCount,
    _In_ ULONG SlotCount,
    _In_ ULONG Capacity,
    _In_ ULONG64 KernelVa,
    _Inout_ PLIST_ENTRY DoneJobs,
    _Inout_ ULONG *Failures,
    _Inout_ NTSTATUS *FirstFailure,
    _Inout_ UINT64 *GoneBitmap)
{
    ULONG index;

    for (index = 0; index < AckCount; index++) {
        NTSTATUS ackStatus = YdSettleReadAck(Unit,
                                             &Acks[index],
                                             SlotCount,
                                             Capacity,
                                             KernelVa,
                                             DoneJobs);
        if (ackStatus == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            if (index < YUMEDISK_READ_BATCH_MAX_ACKS) {
                *GoneBitmap |= (1ull << index);
            }
        } else if (!NT_SUCCESS(ackStatus)) {
            (*Failures)++;
            if (NT_SUCCESS(*FirstFailure)) {
                *FirstFailure = ackStatus;
            }
        }
    }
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
    ULONG failures = 0;
    UINT64 goneBitmap = 0ull;
    NTSTATUS firstFailure = STATUS_SUCCESS;
    KIRQL oldIrql;
    LIST_ENTRY doneJobs;
    LIST_ENTRY doneBatches;
    BOOLEAN page;
    BOOLEAN accepting;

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
    accepting = ((unit->State == YdUnitReady) ||
                 (unit->State == YdUnitPreparing)) &&
                unit->MediaPresent &&
                (unit->Mode == YdPathSlot);
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (page) {
        return YdReadBatchIdle(unit, request);
    }

    /*
     * Validate and allocate the new batch before any ack is settled: a
     * failure after settlement would complete the application's SRBs under a
     * command that reports failure.
     *
     * A batch may arrive while the unit is still Preparing: the application
     * posts data-plane commands as soon as the disk row exists, before
     * PrepareReady exposes the unit. Such a batch is parked in the posted
     * queue without slots; the first system read after Ready fills it. If the
     * unit never reaches Ready, the prepare failure path retires it as
     * CANCELLED.
     */
    if ((request->SlotCount != 0) && !accepting) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    acks = (PYUMEDISK_READ_BATCH_ACK)((PUCHAR)request + sizeof(YUMEDISK_READ_BATCH));

    /* 先结算、再投新槽。SlotCount == 0 是冲刷：退休所有半满批，并给本次
       冲刷自己的 ResultVa 写结果；不覆写被退休批自己的 ack 字段。 */
    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;
        PYUMEDISK_READ_BATCH_RESULT result =
            (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)request->KernelVa;

        YdReadSettleAckList(unit,
                            acks,
                            request->AckCount,
                            request->SlotCount,
                            request->Capacity,
                            request->KernelVa,
                            &doneJobs,
                            &failures,
                            &firstFailure,
                            &goneBitmap);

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
                InsertTailList(&doneBatches, &batch->Link);
            }
            entry = next;
        }

        result->EventCount = 0;
        result->AckFailureCount = failures;
        result->AckFailureStatus = firstFailure;
        result->AckGoneBitmap = goneBitmap;
        /* 与填满退休路径同口径：PendingReadCount 是"还在等槽的读"，
           Reads 还包含已发槽、正在等 ack 的读，不能当积压报给宿主。 */
        result->PendingReadCount = unit->UnissuedReads;
        KeReleaseSpinLock(&unit->Lock, oldIrql);

        YdReadCompleteRetired(&doneBatches);
        YdReadCompleteJobs(&doneJobs);
        return STATUS_SUCCESS;
    }

    posted = (YD_READ_BATCH *)YdAlloc(sizeof(YD_READ_BATCH), YD_TAG_RBATCH);
    if (posted == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    YdReadSettleAckList(unit,
                        acks,
                        request->AckCount,
                        request->SlotCount,
                        request->Capacity,
                        request->KernelVa,
                        &doneJobs,
                        &failures,
                        &firstFailure,
                        &goneBitmap);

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

    /*
     * Acks are already settled, so this command must not fail and must not
     * leave the posted batch in a queue nobody will fill. Re-check the unit
     * under the same lock the sweep takes: either the batch enters a live
     * queue, or it completes as CANCELLED right here.
     */
    accepting = ((unit->State == YdUnitReady) ||
                 (unit->State == YdUnitPreparing)) &&
                unit->MediaPresent &&
                (unit->Mode == YdPathSlot);

    if (!accepting) {
        posted->Retired = TRUE;
        posted->ResultIdle = FALSE;
        posted->ResultEventCount = 0;
        posted->ResultPending = 0;
        posted->ResultStatus = STATUS_CANCELLED;
        InsertTailList(&doneBatches, &posted->Link);
    } else {
        InsertTailList(&unit->PostedReadBatches, &posted->Link);

        /*
         * Preparing parks the batch with NextSlot 0. Only a Ready unit has
         * system reads to fill it; PrepareReady success makes the next
         * YdReadQueue call fill it.
         */
        if (unit->State == YdUnitReady) {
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
        }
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
