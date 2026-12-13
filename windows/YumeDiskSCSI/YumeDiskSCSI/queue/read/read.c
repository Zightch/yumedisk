/*++
    queue/read/read.c - 读 SRB 受理、事件填充、失败结算与清扫。

    一个 READ SRB 就是一个读事件、一个 fragment；READ_BATCH 的一个批里可以混有
    多个 SRB 的事件。fragment 先挂 Unit->PendingReadList，由 YdReadFillLocked 填进
    posted 读批的槽；载荷在 READ_BATCH 的 ack 里给出，结算在 batch.c。页路径不使用
    这里的槽。
--*/

#include "../../core/defs.h"

static
YD_READ_FRAGMENT *
YdTakeUnissuedLocked(
    _Inout_ YD_UNIT *Unit)
{
    PLIST_ENTRY entry;

    for (entry = Unit->PendingReadList.Flink;
         entry != &Unit->PendingReadList;
         entry = entry->Flink) {

        YD_READ_FRAGMENT *fragment = CONTAINING_RECORD(entry, YD_READ_FRAGMENT, Link);

        if (!fragment->Issued && !fragment->Settled) {
            fragment->Issued = TRUE;
            if (Unit->UnissuedReads > 0) {
                Unit->UnissuedReads--;
            }
            return fragment;
        }
    }

    return NULL;
}

static
VOID
YdWriteReadEventLocked(
    _In_ YD_READ_BATCH *Batch,
    _In_ ULONG Slot,
    _In_ const YD_READ_FRAGMENT *Fragment)
{
    PYUMEDISK_READ_SLOT_EVENT event;

    event = (PYUMEDISK_READ_SLOT_EVENT)YdReadSlotAddress(Batch, Slot);
    event->EventId = Fragment->EventId;
    event->DiskHandle = Batch->Unit->DiskHandle;
    event->Reserved0 = 0;
    event->Lba = Fragment->Lba;
    event->BlockCount = Fragment->BlockCount;
    event->DataLength = Fragment->DataLength;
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

        if (batch->Retired || (batch->NextSlot >= batch->SlotCount)) {
            continue;
        }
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

BOOLEAN
YdReadFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PLIST_ENTRY Completed)
{
    for (;;) {
        YD_READ_BATCH *batch;
        YD_READ_FRAGMENT *fragment;

        if (Unit->UnissuedReads == 0) {
            break;
        }

        batch = YdNextReadBatchLocked(Unit);
        if (batch == NULL) {
            break;
        }

        fragment = YdTakeUnissuedLocked(Unit);
        if (fragment == NULL) {
            break;
        }

        YdWriteReadEventLocked(batch, batch->NextSlot, fragment);
        batch->NextSlot++;
        Unit->ReadGroupCursor = batch->GroupId;

        if (batch->NextSlot == batch->SlotCount) {
            RemoveEntryList(&batch->Link);
            batch->Retired = TRUE;
            batch->ResultIdle = FALSE;
            batch->ResultEventCount = batch->NextSlot;
            batch->ResultPending = Unit->UnissuedReads;
            batch->ResultStatus = STATUS_SUCCESS;
            InsertTailList(Completed, &batch->Link);
        }
    }

    return (Unit->UnissuedReads > 0);
}

VOID
YdReadCompleteJobs(
    _Inout_ PLIST_ENTRY Completed)
{
    while (!IsListEmpty(Completed)) {
        PLIST_ENTRY entry = RemoveHeadList(Completed);
        YD_READ_JOB *job = CONTAINING_RECORD(entry, YD_READ_JOB, DoneLink);
        YD_UNIT *unit = job->Unit;

        /*
         * Reads already dropped when the job entered DoneJobs, at the point
         * Outstanding and Copies reached zero. This path only completes the
         * SRB and frees the job; completing the SRB does not touch the unit's
         * data plane, so the idle counter must not wait for it.
         */
        YdSrbComplete(unit->Adapter, job->Srb, job->FirstStatus);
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
    LIST_ENTRY completedJobs;
    BOOLEAN admitted = FALSE;

    InitializeListHead(&completedBatches);
    InitializeListHead(&completedJobs);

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

    /* 一个 READ SRB = 一个读事件 = 一个 fragment；批里可以混多个 SRB 的事件。 */
    job = (YD_READ_JOB *)YdAlloc(sizeof(*job), YD_TAG_READ);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Unit = Unit;
    job->Srb = Srb;
    job->FragmentCount = 1;
    job->Outstanding = 1;
    job->Copies = 0;
    job->FirstStatus = STATUS_SUCCESS;
    job->Done = FALSE;
    InitializeListHead(&job->DoneLink);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State == YdUnitReady) &&
        Unit->MediaPresent &&
        (Unit->Mode == YdPathSlot) &&
        (Unit->SectorSize == sectorSize)) {

        YD_READ_FRAGMENT *fragment = &job->Fragments[0];

        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);

        fragment->Owner = job;
        fragment->EventId = (ULONG64)InterlockedIncrement64(
            (volatile LONG64 *)&Unit->Adapter->NextEventId);
        if (fragment->EventId > Unit->ReadEventHighWater) {
            Unit->ReadEventHighWater = fragment->EventId;
        }
        fragment->ByteOffset = 0;
        fragment->DataLength = length;
        fragment->Lba = Lba;
        fragment->BlockCount = length / sectorSize;
        fragment->Issued = FALSE;
        fragment->Settled = FALSE;

        InsertTailList(&Unit->PendingReadList, &fragment->Link);

        Unit->Reads += 1;
        Unit->UnissuedReads += 1;

        (VOID)YdReadFillLocked(Unit, &completedBatches);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!admitted) {
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    YdReadCompleteRetired(&completedBatches);
    YdReadCompleteJobs(&completedJobs);

    return TRUE;
}

/* 锁内：job 已确定不会再碰数据面，进入 DoneJobs 时递减 Reads。 */
VOID
YdReadJobDoneLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_READ_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    Job->Done = TRUE;
    InsertTailList(DoneJobs, &Job->DoneLink);
    if (Unit->Reads > 0) {
        Unit->Reads--;
    }
}

/* 冷拔/停止：退休所有读批、取消所有未结算 fragment。调用方持有 Unit->Lock。 */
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

        entry = RemoveHeadList(&Unit->PostedReadBatches);
        batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);
        batch->Retired = TRUE;
        batch->ResultIdle = FALSE;
        batch->ResultEventCount = batch->NextSlot;
        batch->ResultPending = 0;
        batch->ResultStatus = Status;
        InsertTailList(DoneBatches, &batch->Link);
    }

    while (!IsListEmpty(&Unit->PendingReadList)) {
        YD_READ_FRAGMENT *fragment;
        YD_READ_JOB *job;

        entry = RemoveHeadList(&Unit->PendingReadList);
        fragment = CONTAINING_RECORD(entry, YD_READ_FRAGMENT, Link);

        if (fragment->Settled) {
            continue;
        }

        fragment->Settled = TRUE;
        if (!fragment->Issued && (Unit->UnissuedReads > 0)) {
            Unit->UnissuedReads--;
        }

        job = fragment->Owner;
        if (NT_SUCCESS(job->FirstStatus)) {
            job->FirstStatus = Status;
        }
        job->Outstanding--;
        if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
            YdReadJobDoneLocked(Unit, job, DoneJobs);
        }
    }

    Unit->UnissuedReads = 0;
}
