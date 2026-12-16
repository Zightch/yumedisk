/*++
    queue/read/read.c - 读 SRB 受理、事件填充、失败结算与清扫。

    一个 READ SRB 对应一个事件。填槽只标记 Issued；ACK 或拆除摘链取得作业，
    直到拷贝结束、进入 DoneJobs 才扣减 Reads。页路径不使用这里的槽。
--*/

#include "../../core/memory.h"
#include "../../scsi/sense.h"
#include "../batch/shared.h"
#include "read.h"

#define YD_TAG_READ             'RdsY'

static
YD_READ_JOB *
YdTakeUnissuedLocked(
    _Inout_ YD_UNIT *Unit)
{
    PLIST_ENTRY entry;

    for (entry = Unit->PendingReadList.Flink;
         entry != &Unit->PendingReadList;
         entry = entry->Flink) {

        YD_READ_JOB *job = CONTAINING_RECORD(entry, YD_READ_JOB, Link);

        if (!job->Issued) {
            job->Issued = TRUE;
            NT_ASSERT(Unit->UnissuedReads > 0);
            Unit->UnissuedReads--;
            return job;
        }
    }

    return NULL;
}

static
VOID
YdWriteReadEventLocked(
    _In_ YD_READ_BATCH *Batch,
    _In_ ULONG Slot,
    _In_ const YD_READ_JOB *Job)
{
    PYUMEDISK_READ_SLOT_EVENT event;

    event = (PYUMEDISK_READ_SLOT_EVENT)YdReadSlotAddress(Batch, Slot);
    event->EventId = Job->EventId;
    event->DiskHandle = Batch->Unit->DiskHandle;
    event->Reserved0 = 0;
    event->Lba = Job->Lba;
    event->BlockCount = Job->BlockCount;
    event->DataLength = Job->DataLength;
}

/* 按 GroupId 轮转：取 GroupId 大于游标的最小批，没有更大的就回绕到最小。 */
static
YD_READ_BATCH *
YdNextReadBatchLocked(
    _Inout_ YD_UNIT *Unit)
{
    PLIST_ENTRY head = &Unit->PostedReadBatches;
    PLIST_ENTRY entry;
    YD_READ_BATCH *after = NULL;
    YD_READ_BATCH *first = NULL;
    ULONG cursor = Unit->ReadGroupCursor;

    for (entry = head->Flink; entry != head; entry = entry->Flink) {
        YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);

        NT_ASSERT(batch->NextSlot < batch->SlotCount);
        if ((first == NULL) || (batch->GroupId < first->GroupId)) {
            first = batch;
        }
        if ((batch->GroupId > cursor) &&
            ((after == NULL) || (batch->GroupId < after->GroupId))) {
            after = batch;
        }
    }

    return (after != NULL) ? after : first;
}

VOID
YdReadFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PLIST_ENTRY Completed)
{
    while (Unit->UnissuedReads != 0) {
        YD_READ_JOB *job;
        YD_READ_BATCH *batch = YdNextReadBatchLocked(Unit);

        if (batch == NULL) {
            break;
        }

        job = YdTakeUnissuedLocked(Unit);
        if (job == NULL) {
            break;
        }

        YdWriteReadEventLocked(batch, batch->NextSlot, job);
        batch->NextSlot++;
        Unit->ReadGroupCursor = batch->GroupId;

        if (batch->NextSlot == batch->SlotCount) {
            YdReadRetireBatchLocked(batch, Completed, STATUS_SUCCESS, FALSE,
                                    Unit->UnissuedReads);
        }
    }
}

VOID
YdReadCompleteJobs(
    _Inout_ PLIST_ENTRY Completed)
{
    while (!IsListEmpty(Completed)) {
        PLIST_ENTRY entry = RemoveHeadList(Completed);
        YD_READ_JOB *job = CONTAINING_RECORD(entry, YD_READ_JOB, Link);
        YdSrbComplete(job->Unit->Adapter, job->Srb, job->Status);
        YdFree(job);
    }
}

BOOLEAN
YdReadQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba)
{
    ULONG length = Srb->DataTransferLength;
    ULONG sectorSize;
    YD_READ_JOB *job;
    KIRQL oldIrql;
    LIST_ENTRY completedBatches;
    BOOLEAN admitted = FALSE;

    InitializeListHead(&completedBatches);

    if (length == 0) {
        YdSrbSetStatus(Srb, STATUS_INVALID_PARAMETER);
        return FALSE;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    sectorSize = Unit->SectorSize;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (sectorSize == 0) {
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    job = (YD_READ_JOB *)YdAlloc(sizeof(*job), YD_TAG_READ);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Unit = Unit;
    job->Srb = Srb;
    job->DataLength = length;
    job->Lba = Lba;
    job->BlockCount = length / sectorSize;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State == YdUnitReady) &&
        Unit->MediaPresent &&
        (Unit->Mode == YdPathSlot) &&
        (Unit->SectorSize == sectorSize)) {

        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);

        job->EventId = (ULONG64)InterlockedIncrement64(
            (volatile LONG64 *)&Unit->Adapter->NextEventId);
        if (job->EventId > Unit->ReadEventHighWater) {
            Unit->ReadEventHighWater = job->EventId;
        }
        InsertTailList(&Unit->PendingReadList, &job->Link);

        Unit->Reads += 1;
        Unit->UnissuedReads += 1;

        YdReadFillLocked(Unit, &completedBatches);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!admitted) {
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    YdReadCompleteRetired(&completedBatches);

    return TRUE;
}

/* 锁内：job 已确定不会再碰数据面，进入 DoneJobs 时递减 Reads。 */
VOID
YdReadJobDoneLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_READ_JOB *Job,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    NT_ASSERT(Unit->Reads > 0);
    Job->Status = Status;
    InsertTailList(DoneJobs, &Job->Link);
    Unit->Reads--;
}

/* 已被 ACK 取走的作业由其完成，拆除通过 Reads 等待锁外拷贝。 */
VOID
YdReadSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    PLIST_ENTRY entry;

    while (!IsListEmpty(&Unit->PostedReadBatches)) {
        YD_READ_BATCH *batch;

        entry = Unit->PostedReadBatches.Flink;
        batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);
        YdReadRetireBatchLocked(batch, DoneBatches, Status, FALSE, 0);
    }

    while (!IsListEmpty(&Unit->PendingReadList)) {
        entry = RemoveHeadList(&Unit->PendingReadList);
        YdReadJobDoneLocked(Unit, CONTAINING_RECORD(entry, YD_READ_JOB, Link), Status, DoneJobs);
    }

    Unit->UnissuedReads = 0;
}
