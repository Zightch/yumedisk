/*++
    queue/read/batch.c - READ_BATCH：先结算上一批 ack，再投本批读槽。

    页路径：批仍然受理，但不填槽、不报错，按 idle 返回。
--*/

#include "../../core/memory.h"
#include "../../core/protocol.h"
#include "../../unit/unit.h"
#include "../batch/shared.h"
#include "read.h"

#define YD_TAG_RBATCH           'CdsY'
#define YD_READ_IDLE_FLAG       YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE

static
VOID
YdReadBatchComplete(
    _Inout_ YD_READ_BATCH *Batch)
{
    PYUMEDISK_READ_BATCH_RESULT result;

    result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)Batch->ResultVa;

    *result = Batch->Result;

    YdComplete(Batch->Completion, Batch->ResultStatus);

    YdFree(Batch);
}

VOID
YdReadRetireBatchLocked(
    _Inout_ YD_READ_BATCH *Batch,
    _Inout_ PLIST_ENTRY Completed,
    _In_ NTSTATUS Status,
    _In_ BOOLEAN Idle,
    _In_ ULONG Pending)
{
    RemoveEntryList(&Batch->Link);
    Batch->Result.EventCount = Batch->NextSlot | (Idle ? YD_READ_IDLE_FLAG : 0u);
    Batch->Result.PendingReadCount = Pending;
    Batch->ResultStatus = Status;
    InsertTailList(Completed, &Batch->Link);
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
YD_READ_JOB *
YdClaimIssuedReadLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 EventId)
{
    PLIST_ENTRY entry;

    for (entry = Unit->PendingReadList.Flink;
         entry != &Unit->PendingReadList;
         entry = entry->Flink) {

        YD_READ_JOB *job = CONTAINING_RECORD(entry, YD_READ_JOB, Link);

        if (job->Issued && (job->EventId == EventId)) {
            RemoveEntryList(entry);
            return job;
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

/* 先认领再校验。载荷无效也必须完成对应 SRB；宿主报错或复制失败不算协议拒绝。 */
static NTSTATUS
YdSettleReadAck(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_READ_BATCH *Request,
    _In_ const YUMEDISK_READ_BATCH_ACK *Ack,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    YD_READ_JOB *job;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;
    NTSTATUS ioStatus = NT_SUCCESS(Ack->IoStatus) ? STATUS_SUCCESS : Ack->IoStatus;
    ULONG64 source = Ack->PayloadVa;

    if (Ack->EventId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    job = YdClaimIssuedReadLocked(Unit, Ack->EventId);
    if (job == NULL) {
        status = (Ack->EventId <= Unit->ReadEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE : STATUS_NOT_FOUND;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return status;
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    /* 作业已摘链，重复 ACK 和拆除均不可再认领；Reads 仍涵盖整个锁外拷贝。 */
    if (NT_SUCCESS(ioStatus)) {
        if ((Ack->DataLength != job->DataLength) ||
            ((source == 0) && !YdReadPayloadInRange(Ack, Request->SlotCount, Request->Capacity))) {
            status = STATUS_INVALID_PARAMETER;
            ioStatus = status;
        } else if (job->Srb->DataBuffer != NULL) {
            if (source == 0) {
                source = Request->KernelVa + Ack->PayloadOffset;
            }
            __try {
                RtlCopyMemory(job->Srb->DataBuffer, (PVOID)(ULONG_PTR)source, job->DataLength);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                ioStatus = STATUS_INVALID_USER_BUFFER;
            }
        }
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    YdReadJobDoneLocked(Unit, job, ioStatus, DoneJobs);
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

static BOOLEAN
YdReadSettleAckList(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_READ_BATCH *Request,
    _Inout_ PLIST_ENTRY DoneJobs,
    _Out_ PYUMEDISK_READ_BATCH_RESULT Result)
{
    const YUMEDISK_READ_BATCH_ACK *acks = (const YUMEDISK_READ_BATCH_ACK *)(Request + 1);
    ULONG index;
    BOOLEAN direct = FALSE;

    RtlZeroMemory(Result, sizeof(*Result));
    for (index = 0; index < Request->AckCount; index++) {
        NTSTATUS status = YdSettleReadAck(Unit, Request, &acks[index], DoneJobs);
        if (acks[index].PayloadVa) direct = TRUE;
        if (status == (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE) {
            Result->AckGoneBitmap |= (1ull << index);
        } else if (!NT_SUCCESS(status)) {
            if (Result->AckFailureCount++ == 0) {
                Result->AckFailureStatus = status;
            }
        }
    }
    return direct;
}

NTSTATUS
YdReadBatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion)
{
    PYUMEDISK_READ_BATCH request;
    YD_UNIT *unit;
    YD_READ_BATCH *posted;
    NTSTATUS status;
    BOOLEAN direct;
    ULONG payloadLength = 0;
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
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    unit = &Adapter->Unit;
    request = (PYUMEDISK_READ_BATCH)Message->Payload;

    if ((request->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (payloadLength != YUMEDISK_READ_BATCH_SIZE(request->AckCount)) {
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
    accepting = YdCanAcceptSlotsLocked(unit);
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

    /* 先结算、再投新槽。SlotCount == 0 是冲刷：退休所有半满批，并给本次
       冲刷自己的 ResultVa 写结果；不覆写被退休批自己的 ack 字段。 */
    if (request->SlotCount == 0) {
        PLIST_ENTRY entry;
        PYUMEDISK_READ_BATCH_RESULT result =
            (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)request->KernelVa;

        YUMEDISK_READ_BATCH_RESULT settled;
        YdReadSettleAckList(unit, request, &doneJobs, &settled);

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        entry = unit->PostedReadBatches.Flink;
        while (entry != &unit->PostedReadBatches) {
            YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);
            PLIST_ENTRY next = entry->Flink;

            if (batch->NextSlot > 0) {
                YdReadRetireBatchLocked(batch, &doneBatches, STATUS_SUCCESS, FALSE, 0);
            }
            entry = next;
        }

        *result = settled;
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

    RtlZeroMemory(posted, sizeof(*posted));
    /* A consumed DIRECT lease must not wait for a future SRB. */
    direct = YdReadSettleAckList(unit, request, &doneJobs, &posted->Result);
    posted->Unit = unit;
    posted->BatchId = Message->Header.TxId;
    posted->ResultVa = request->KernelVa;
    posted->SlotCount = request->SlotCount;
    posted->GroupId = request->GroupId;
    posted->Completion = Completion;

    KeAcquireSpinLock(&unit->Lock, &oldIrql);

    /*
     * Acks are already settled, so this command must not fail and must not
     * leave the posted batch in a queue nobody will fill. Re-check the unit
     * under the same lock the sweep takes: either the batch enters a live
     * queue, or it completes as CANCELLED right here.
     */
    if (!YdCanAcceptSlotsLocked(unit) || (direct && unit->State != YdUnitReady)) {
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
            YdReadFillLocked(unit, &doneBatches);

            if ((posted->NextSlot < posted->SlotCount) &&
                (direct || (posted->NextSlot > 0 && unit->UnissuedReads == 0))) {
                YdReadRetireBatchLocked(posted, &doneBatches, STATUS_SUCCESS, TRUE, 0);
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
            YdReadRetireBatchLocked(batch, &done, Status, FALSE, 0);
            found = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdReadCompleteRetired(&done);
    return found;
}
