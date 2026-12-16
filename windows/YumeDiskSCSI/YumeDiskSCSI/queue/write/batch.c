/*++
    queue/write/batch.c - WRITE_BATCH 的提交、flush 结算、取消与完成。

    页路径：批仍然受理，但不填槽、不报错，按 idle 返回。
--*/

#include "../../core/memory.h"
#include "../../core/protocol.h"
#include "../../unit/unit.h"
#include "../batch/shared.h"
#include "write.h"

#define YD_TAG_WBATCH           'BdsY'

VOID
YdWriteCheckRetireBatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_BATCH *Batch,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    if ((Batch->InFlight != 0) ||
        (!Batch->CancelRequested && !Batch->FlushRequested && (Batch->NextSlot < Batch->SlotCount))) {
        return;
    }

    /* 已受理的批不论填满、被冲刷还是被取消，退休后都以 STATUS_SUCCESS
       完成；逐项结果只由结果缓冲交代。 */
    RemoveEntryList(&Batch->Link);
    Batch->ResultPending = (Batch->PendingAtFull != 0u) ? Batch->PendingAtFull : Unit->Writes;
    InsertTailList(DoneBatches, &Batch->Link);
}

/* 批的 owner 在锁外完成：先写结果头，再回调。已入队的确认项在单元锁内
   取，最多携带固定数量，其余顺延到后续结果。批已完成受理，回调恒为
   STATUS_SUCCESS。 */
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
        BOOLEAN delivering;

        result->FilledCount = batch->NextSlot;
        result->PendingWriteCount = batch->ResultPending;
        result->AckStatus[0] = batch->AckStatus[0];
        result->AckStatus[1] = batch->AckStatus[1];

        KeAcquireSpinLock(&batch->Unit->Lock, &oldIrql);
        YdWriteCloseFillLocked(batch->Unit, result);
        delivering = result->ClosedCount != 0;
        if (delivering) {
            batch->Unit->WriteCloseDeliveries++;
        }
        KeReleaseSpinLock(&batch->Unit->Lock, oldIrql);

        /* 弹出不能越过携带终态的批完成回调。回调返回后不再访问结果缓冲。 */
        YdComplete(batch->Completion, STATUS_SUCCESS);
        if (delivering) {
            KeAcquireSpinLock(&batch->Unit->Lock, &oldIrql);
            NT_ASSERT(batch->Unit->WriteCloseDeliveries != 0);
            batch->Unit->WriteCloseDeliveries--;
            KeReleaseSpinLock(&batch->Unit->Lock, oldIrql);
            YdUnitSignalProgress(batch->Unit);
        }
        YdFree(batch);
    }
}

BOOLEAN
YdWriteCancelBatch(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 BatchId)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    LIST_ENTRY done;
    BOOLEAN found = FALSE;

    InitializeListHead(&done);
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    for (entry = Unit->PostedWriteBatches.Flink;
         entry != &Unit->PostedWriteBatches;
         entry = entry->Flink) {

        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);

        if (batch->BatchId == BatchId) {
            batch->CancelRequested = TRUE;
            YdWriteCheckRetireBatchLocked(Unit, batch, &done);
            found = TRUE;
            break;
        }
    }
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
    ULONG index;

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
    result->AckStatus[0] = 0;
    result->AckStatus[1] = 0;
    /* 页路径不结算 ack：宿主带来的每一项都如实报告为未尝试。 */
    for (index = 0; index < Request->AckCount; index++) {
        result->AckStatus[(index >> 5) & 1u] |=
            ((UINT64)YUMEDISK_WRITE_ACK_STATUS_UNATTEMPTED) <<
                ((index & 31u) * 2u);
    }
    result->ClosedCount = 0;
    result->Reserved3 = 0;

    return STATUS_SUCCESS;
}

/* 逐项结算 ack，把完成码按项写进 AckStatus：已结算（含 DIRECT 拷贝失败，
   事件失败由 Closed[] 表达）写 0，事件已不在写 1，其余失败写 2。 */
static
VOID
YdWriteSettleAckList(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_BATCH *Request,
    _Inout_ PLIST_ENTRY DoneJobs,
    _Out_writes_(2) UINT64 *AckStatus)
{
    const YUMEDISK_WRITE_ACK_RANGE *acks = (const YUMEDISK_WRITE_ACK_RANGE *)(Request + 1);
    ULONG index;

    AckStatus[0] = 0;
    AckStatus[1] = 0;

    for (index = 0; index < Request->AckCount; index++) {
        NTSTATUS ackStatus = YdWriteSettleAck(Unit, &acks[index], DoneJobs);
        UINT32 code;

        if (NT_SUCCESS(ackStatus) ||
            (ackStatus == STATUS_INVALID_USER_BUFFER)) {
            code = YUMEDISK_WRITE_ACK_STATUS_SETTLED;
        } else if (ackStatus == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            code = YUMEDISK_WRITE_ACK_STATUS_GONE;
        } else {
            code = YUMEDISK_WRITE_ACK_STATUS_INVALID;
        }

        AckStatus[(index >> 5) & 1u] |=
            (UINT64)code << ((index & 31u) * 2u);
    }
}

static
NTSTATUS
YdWriteParseBatch(
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _Out_ const YUMEDISK_WRITE_BATCH **Request)
{
    const YUMEDISK_WRITE_BATCH *request;
    ULONG payloadLength = 0;
    NTSTATUS status;

    *Request = NULL;
    status = YdValidateHeader(Message, MessageSize, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if ((payloadLength < YUMEDISK_WRITE_BATCH_BASE_SIZE) ||
        (Message->Header.DiskHandle != YD_TARGET_ID)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (const YUMEDISK_WRITE_BATCH *)Message->Payload;
    if ((request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
        (payloadLength < YUMEDISK_WRITE_BATCH_REQUEST_SIZE(request->AckCount)) ||
        (request->KernelVa == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (request->Capacity < (ULONG)sizeof(YUMEDISK_WRITE_BATCH_RESULT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    *Request = request;
    return STATUS_SUCCESS;
}

static
NTSTATUS
YdWriteFlushBatches(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_BATCH *Request)
{
    PYUMEDISK_WRITE_BATCH_RESULT result = (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)Request->KernelVa;
    LIST_ENTRY doneJobs;
    LIST_ENTRY doneBatches;
    PLIST_ENTRY entry;
    UINT64 ackStatus[2];
    KIRQL oldIrql;

    InitializeListHead(&doneJobs);
    InitializeListHead(&doneBatches);
    YdWriteSettleAckList(Unit, Request, &doneJobs, ackStatus);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    entry = Unit->PostedWriteBatches.Flink;
    while (entry != &Unit->PostedWriteBatches) {
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        entry = entry->Flink;
        batch->FlushRequested = TRUE;
        YdWriteCheckRetireBatchLocked(Unit, batch, &doneBatches);
    }

    /* 零槽请求只返回自己携带的 ACK 结果。被冲刷的批保留各自的 ACK 结果。 */
    result->FilledCount = 0;
    result->PendingWriteCount = (Unit->Writes > 0) ? (UINT32)Unit->Writes : 0u;
    result->AckStatus[0] = ackStatus[0];
    result->AckStatus[1] = ackStatus[1];
    YdWriteCloseFillLocked(Unit, result);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (result->ClosedCount != 0) {
        YdUnitSignalProgress(Unit);
    }
    YdWriteCompleteBatches(&doneBatches);
    YdWriteCompleteJobs(&doneJobs);
    return STATUS_SUCCESS;
}

/* 从结算 ACK 开始，驱动已受理该批。后续结果都由完成回调交付。 */
static
VOID
YdWritePostBatch(
    _Inout_ YD_WRITE_BATCH *Batch,
    _In_ const YUMEDISK_WRITE_BATCH *Request,
    _In_ ULONG SectorSize)
{
    YD_UNIT *unit = Batch->Unit;
    LIST_ENTRY doneBatches;
    LIST_ENTRY doneJobs;
    KIRQL oldIrql;

    InitializeListHead(&doneBatches);
    InitializeListHead(&doneJobs);
    YdWriteSettleAckList(unit, Request, &doneJobs, Batch->AckStatus);

    /* 结算 ACK 期间单元可能停止或重新配置。旧批不能再挂队时，按零个已填槽完成。 */
    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    if (!YdCanAcceptSlotsLocked(unit) || (unit->SectorSize != SectorSize)) {
        InsertTailList(&doneBatches, &Batch->Link);
    } else {
        /* Preparing 期间允许挂队，等单元进入 Ready 后再填槽。 */
        InsertTailList(&unit->PostedWriteBatches, &Batch->Link);

        /* 没有待填的写请求时立即返回 ACK 结果，让宿主释放 DIRECT 租约。 */
        if ((Request->AckCount != 0) && (unit->Writes == 0)) {
            Batch->FlushRequested = TRUE;
            YdWriteCheckRetireBatchLocked(unit, Batch, &doneBatches);
        }
    }
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    YdWriteDrain(unit, &doneBatches, &doneJobs);
    YdWriteCompleteJobs(&doneJobs);
    YdWriteCompleteBatches(&doneBatches);
}

NTSTATUS
YdWriteBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion)
{
    const YUMEDISK_WRITE_BATCH *request;
    YD_UNIT *unit = &Adapter->Unit;
    YD_WRITE_BATCH *posted;
    NTSTATUS status;
    KIRQL oldIrql;
    BOOLEAN pageMode;
    BOOLEAN canAcceptSlots;
    ULONG sectorSize;
    ULONG payloadCapacity;

    status = YdWriteParseBatch(Message, MessageSize, &request);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    pageMode = (unit->Mode == YdPathPage);
    sectorSize = unit->SectorSize;
    canAcceptSlots = YdCanAcceptSlotsLocked(unit);
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (pageMode) {
        return YdWriteBatchIdle(unit, request);
    }
    if (request->SlotCount == 0) {
        return YdWriteFlushBatches(unit, request);
    }

    if (Message->Header.TxId == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (request->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (!canAcceptSlots || (sectorSize == 0)) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    payloadCapacity = YdWritePayloadCapacity(request->SlotCapacity, sectorSize);
    if ((payloadCapacity == 0) ||
        (YUMEDISK_WRITE_BATCH_SIZE(request->SlotCount, request->SlotCapacity) > request->Capacity)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    posted = (YD_WRITE_BATCH *)YdAlloc(sizeof(YD_WRITE_BATCH), YD_TAG_WBATCH);
    if (posted == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(posted, sizeof(*posted));

    posted->Unit = unit;
    posted->BatchId = Message->Header.TxId;
    posted->ResultVa = request->KernelVa;
    posted->SlotCount = request->SlotCount;
    posted->SlotCapacity = request->SlotCapacity;
    posted->PayloadCapacity = payloadCapacity;
    posted->Completion = Completion;

    YdWritePostBatch(posted, request, sectorSize);
    return STATUS_PENDING;
}
