/*++
    queue/write/batch.c - WRITE_BATCH 的提交、flush 收口、取消与完成。

    页路径：批仍然受理，但不填槽、不报错，按 idle 返回。
--*/

#include "../../core/defs.h"

VOID
YdWriteRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    RemoveEntryList(&Batch->Link);
    Batch->Retired = TRUE;
    Batch->ResultFilled = Batch->NextSlot;
    Batch->ResultPending = (Batch->PendingAtFull != 0u)
        ? Batch->PendingAtFull
        : Unit->Writes;
    Batch->ResultStatus = Status;
    InsertTailList(DoneBatches, &Batch->Link);
}

VOID
YdWriteCheckRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    if (Batch->Retired || (Batch->InFlight != 0)) {
        return;
    }

    if (Batch->CancelRequested) {
        YdWriteRetireBatchLocked(Unit, Batch, Batch->ResultStatus, DoneBatches);
    } else if (Batch->NextSlot >= Batch->SlotCount) {
        YdWriteRetireBatchLocked(Unit, Batch, STATUS_SUCCESS, DoneBatches);
    } else if (Batch->FlushRequested && (Batch->NextSlot > 0)) {
        YdWriteRetireBatchLocked(Unit, Batch, Batch->ResultStatus, DoneBatches);
    }
}

/* 批的 owner 在锁外完成：先写结果头，再回调。确认列表在单元锁内取，最多
   携带固定数量的已终结 EventId，其余顺延到后续结果。 */
VOID
YdWriteCompleteBatches(
    _Inout_ PLIST_ENTRY Done)
{
    while (!IsListEmpty(Done)) {
        PLIST_ENTRY entry = RemoveHeadList(Done);
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        PYUMEDISK_WRITE_BATCH_RESULT result =
            (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;
        KIRQL oldIrql;

        result->FilledCount = batch->ResultFilled;
        result->PendingWriteCount = batch->ResultPending;
        result->AckFailureCount = batch->AckFailureCount;
        result->AckFailureStatus = batch->AckFailureStatus;
        result->AckGoneBitmap = batch->AckGoneBitmap;

        /*
         * 失败批不携带写事件确认项：宿主不读失败批的结果缓冲，确认项留在
         * WriteCloseList 上，交给下一个成功结果或拆除时的 sweep。
         */
        if (NT_SUCCESS(batch->ResultStatus)) {
            KeAcquireSpinLock(&batch->Unit->Lock, &oldIrql);
            YdWriteCloseFillLocked(batch->Unit, result);
            KeReleaseSpinLock(&batch->Unit->Lock, oldIrql);
        } else {
            result->ClosedCount = 0;
            result->Reserved3 = 0;
        }

        /* 确认项送进结果缓冲会改变排水谓词（写批结果总是回给宿主）。 */
        if (result->ClosedCount != 0) {
            YdUnitSignalProgress(batch->Unit);
        }

        if (batch->CompletionRoutine != 0) {
            PYUMEDISK_CONTROL_COMPLETE_ROUTINE routine =
                (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)batch->CompletionRoutine;
            routine(batch->CompletionContext, batch->Token, batch->ResultStatus);
        }

        YdFree(batch);
    }
}

BOOLEAN
YdWriteBatchCancelLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    PLIST_ENTRY entry;

    for (entry = Unit->PostedWriteBatches.Flink;
         entry != &Unit->PostedWriteBatches;
         entry = entry->Flink) {

        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);

        if (batch->BatchId != BatchId) {
            continue;
        }

        if (batch->InFlight != 0) {
            batch->CancelRequested = TRUE;
            batch->ResultStatus = Status;
        } else {
            YdWriteRetireBatchLocked(Unit, batch, Status, DoneBatches);
        }
        return TRUE;
    }

    return FALSE;
}

BOOLEAN
YdWriteCancelBatch(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    LIST_ENTRY done;
    BOOLEAN found;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    found = YdWriteBatchCancelLocked(Unit, BatchId, Status, &done);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdWriteCompleteBatches(&done);
    return found;
}

/* 页路径：不填槽、不结算 ack，结果按 idle 返回。 */
static
NTSTATUS
YdWriteBatchIdle(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_BATCH *Request)
{
    PYUMEDISK_WRITE_BATCH_RESULT result;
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

    result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)Request->KernelVa;
    result->FilledCount = 0;
    result->PendingWriteCount = 0;
    result->AckFailureCount = 0;
    result->AckFailureStatus = 0;
    result->AckGoneBitmap = 0;
    result->ClosedCount = 0;
    result->Reserved3 = 0;

    return STATUS_SUCCESS;
}

static
VOID
YdWriteSettleAckList(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Acks,
    _In_ ULONG AckCount,
    _Inout_ PLIST_ENTRY DoneJobs,
    _Inout_ ULONG *Failures,
    _Inout_ NTSTATUS *FirstFailure,
    _Inout_ UINT64 *GoneBitmap)
{
    ULONG index;

    for (index = 0; index < AckCount; index++) {
        NTSTATUS ackStatus = YdWriteSettleAck(Unit, &Acks[index], DoneJobs);

        if (ackStatus == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            if (index < YUMEDISK_WRITE_BATCH_MAX_ACKS) {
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
    YD_UNIT *unit;
    YD_WRITE_BATCH *posted;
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
    ULONG sectorSize;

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
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    unit = &Adapter->Unit;
    request = (PYUMEDISK_WRITE_BATCH)Message->Payload;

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
    if (request->Capacity < (ULONG)sizeof(YUMEDISK_WRITE_BATCH_RESULT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    page = (unit->Mode == YdPathPage);
    sectorSize = unit->SectorSize;
    accepting = ((unit->State == YdUnitReady) ||
                 (unit->State == YdUnitPreparing)) &&
                unit->MediaPresent &&
                (unit->Mode == YdPathSlot);
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (page) {
        return YdWriteBatchIdle(unit, request);
    }

    /*
     * 失败分两种：
     *
     * 1. ack 结算之前的失败（参数、缓冲、分配）直接返回失败状态。这类失败不可
     *    重试：命令整体失败，本批结果作废。
     * 2. ack 结算之后的失败只出现在拆除过程中：单元停止 sweep、取消槽、会话
     *    关闭都把已投批以 STATUS_CANCELLED 完成。宿主在这一段不重发 ack、也不
     *    读结果缓冲。
     */
    if (request->SlotCount != 0) {
        ULONG payloadCapacity;
        ULONG64 needed;

        if (Message->Header.TxId == 0) {
            return STATUS_INVALID_PARAMETER;
        }
        if (request->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (!accepting || (sectorSize == 0)) {
            return STATUS_DEVICE_NOT_CONNECTED;
        }

        payloadCapacity = YdWritePayloadCapacity(request->SlotCapacity,
                                                 sectorSize);
        if (payloadCapacity == 0) {
            return STATUS_BUFFER_TOO_SMALL;
        }

        needed = (ULONG64)YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
                 ((ULONG64)request->SlotCount * request->SlotCapacity);
        if (needed > request->Capacity) {
            return STATUS_BUFFER_TOO_SMALL;
        }
    }

    acks = (PYUMEDISK_WRITE_ACK_RANGE)((PUCHAR)request + sizeof(YUMEDISK_WRITE_BATCH));

    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;
        PYUMEDISK_WRITE_BATCH_RESULT result =
            (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)request->KernelVa;

        YdWriteSettleAckList(unit,
                             acks,
                             request->AckCount,
                             &doneJobs,
                             &failures,
                             &firstFailure,
                             &goneBitmap);

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        entry = unit->PostedWriteBatches.Flink;
        while (entry != &unit->PostedWriteBatches) {
            YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
            PLIST_ENTRY next = entry->Flink;

            if (batch->InFlight != 0) {
                batch->FlushRequested = TRUE;
            } else {
                RemoveEntryList(&batch->Link);
                batch->Retired = TRUE;
                batch->ResultFilled = batch->NextSlot;
                batch->ResultPending = (batch->PendingAtFull != 0u)
                    ? batch->PendingAtFull
                    : unit->Writes;
                InsertTailList(&doneBatches, &batch->Link);
            }
            entry = next;
        }

        /* This flush request owns its result buffer; the retired batches keep
           the ack counts recorded when they were submitted. */
        result->FilledCount = 0;
        result->PendingWriteCount = (unit->Writes > 0) ? (UINT32)unit->Writes : 0u;
        result->AckFailureCount = failures;
        result->AckFailureStatus = firstFailure;
        result->AckGoneBitmap = goneBitmap;
        YdWriteCloseFillLocked(unit, result);
        KeReleaseSpinLock(&unit->Lock, oldIrql);

        if (result->ClosedCount != 0) {
            YdUnitSignalProgress(unit);
        }
        YdWriteCompleteBatches(&doneBatches);
        YdWriteCompleteJobs(&doneJobs);
        return STATUS_SUCCESS;
    }

    posted = (YD_WRITE_BATCH *)YdAlloc(sizeof(YD_WRITE_BATCH), YD_TAG_WBATCH);
    if (posted == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(posted, sizeof(*posted));

    posted->Unit = unit;
    posted->BatchId = Message->Header.TxId;
    posted->ResultVa = request->KernelVa;
    posted->Capacity = request->Capacity;
    posted->SlotCount = request->SlotCount;
    posted->SlotCapacity = request->SlotCapacity;
    posted->PayloadCapacity = YdWritePayloadCapacity(request->SlotCapacity,
                                                     sectorSize);
    posted->NextSlot = 0;
    posted->InFlight = 0;
    posted->GroupId = request->GroupId;
    posted->CompletionContext = CompletionContext;
    posted->Token = Token;
    posted->CompletionRoutine = CompletionRoutine;
    posted->ResultStatus = STATUS_SUCCESS;
    posted->Retired = FALSE;

    YdWriteSettleAckList(unit,
                         acks,
                         request->AckCount,
                         &doneJobs,
                         &failures,
                         &firstFailure,
                         &goneBitmap);

    posted->AckFailureCount = failures;
    posted->AckFailureStatus = firstFailure;
    posted->AckGoneBitmap = goneBitmap;

    KeAcquireSpinLock(&unit->Lock, &oldIrql);

    /*
     * Acks are already settled, so this command must not fail and must not
     * leave the posted batch in a queue nobody will fill. Re-check the unit
     * under the same lock the sweep takes. The sector size is part of the
     * identity: a stop followed by a reconfigure must not let a batch built
     * for the old geometry enter the new unit. A batch that arrives while the
     * unit is Preparing is parked without slots; the first system write after
     * Ready fills it, and a prepare failure retires it as CANCELLED.
     *
     * A batch that carried acks but has no writer left to fill its slots must
     * not stay posted either: the host releases direct-write media leases only
     * when the post that carried those acks completes. The decision is made in
     * this critical section, before any other path can see the batch: retiring
     * it here removes it from PostedWriteBatches, so a concurrent flush,
     * CANCEL_SLOT or sweep can never retire and free the batch while this
     * command still holds the pointer. It completes with the slots filled so
     * far (zero); the host posts a fresh batch for future writes.
     */
    accepting = ((unit->State == YdUnitReady) ||
                 (unit->State == YdUnitPreparing)) &&
                unit->MediaPresent &&
                (unit->Mode == YdPathSlot) &&
                (unit->SectorSize == sectorSize);

    if (!accepting) {
        posted->Retired = TRUE;
        posted->ResultFilled = 0;
        posted->ResultPending = 0;
        posted->ResultStatus = STATUS_CANCELLED;
        InsertTailList(&doneBatches, &posted->Link);
    } else {
        InsertTailList(&unit->PostedWriteBatches, &posted->Link);

        if ((request->AckCount != 0) &&
            (unit->Writes == 0) &&
            IsListEmpty(&unit->PendingWriteList)) {
            YdWriteRetireBatchLocked(unit, posted, STATUS_SUCCESS, &doneBatches);
        }
    }

    KeReleaseSpinLock(&unit->Lock, oldIrql);

    YdWriteDrain(unit, &doneBatches, &doneJobs);
    YdWriteCompleteJobs(&doneJobs);
    YdWriteCompleteBatches(&doneBatches);

    return STATUS_PENDING;
}
