/*++
    queue/read/read.c - 读 SRB 受理、分片、事件填充、失败结算与清扫。

    槽路径按 ConfigureUnit 的 ReadSplitBytes 把一个 READ SRB 切成多个
    fragment，每个 fragment 一个 EventId；0 表示不主动分片。fragment 先挂
    Unit->PendingReadList，由 YdReadFillLocked 填进 posted 读批的槽；载荷在
    READ_BATCH 的 ack 里给出，结算在 batch.c。页路径不使用这里的分片。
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

        YdSrbComplete(job->Unit->Adapter, job->Srb, job->FirstStatus);
        YdFree(job);
    }
}

/* 失败一笔读：未发槽的兄弟一并失败；已发槽的兄弟等各自 ack。
   调用方必须持有 Unit->Lock。 */
VOID
YdReadFailJob(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_READ_JOB *Job,
    _In_ NTSTATUS Status)
{
    ULONG index;

    if (NT_SUCCESS(Job->FirstStatus)) {
        Job->FirstStatus = Status;
    }

    for (index = 0; index < Job->FragmentCount; index++) {
        YD_READ_FRAGMENT *fragment = &Job->Fragments[index];

        if (fragment->Settled || fragment->Issued) {
            continue;
        }

        fragment->Settled = TRUE;
        RemoveEntryList(&fragment->Link);
        if (Unit->UnissuedReads > 0) {
            Unit->UnissuedReads--;
        }
        if (Unit->Reads > 0) {
            Unit->Reads--;
        }
        Job->Outstanding--;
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
    ULONG splitBytes;
    ULONG stride;
    ULONG fragmentCount;
    ULONG index;
    SIZE_T allocation;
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
    splitBytes = Unit->ReadSplitBytes;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (sectorSize == 0) {
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    /* 槽路径按 ReadSplitBytes 分片；0 表示不主动分片。ConfigureUnit 已经
       保证非零分片是扇区大小的整数倍。 */
    stride = (splitBytes != 0) ? splitBytes : length;
    fragmentCount = 1 + ((length - 1) / stride);

    allocation = sizeof(YD_READ_JOB) +
                 ((SIZE_T)(fragmentCount - 1) * sizeof(YD_READ_FRAGMENT));

    job = (YD_READ_JOB *)YdAlloc(allocation, YD_TAG_READ);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, allocation);
    job->Unit = Unit;
    job->Srb = Srb;
    job->FragmentCount = fragmentCount;
    job->Outstanding = fragmentCount;
    job->Copies = 0;
    job->FirstStatus = STATUS_SUCCESS;
    job->Done = FALSE;
    InitializeListHead(&job->DoneLink);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State == YdUnitReady) &&
        Unit->MediaPresent &&
        (Unit->Mode == YdPathSlot) &&
        (Unit->SectorSize == sectorSize) &&
        (Unit->ReadSplitBytes == splitBytes)) {

        ULONG byteOffset = 0;

        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);

        for (index = 0; index < fragmentCount; index++) {
            YD_READ_FRAGMENT *fragment = &job->Fragments[index];
            ULONG fragmentLength = stride;

            if (fragmentLength > length - byteOffset) {
                fragmentLength = length - byteOffset;
            }

            fragment->Owner = job;
            fragment->EventId = (ULONG64)InterlockedIncrement64(
                (volatile LONG64 *)&Unit->Adapter->NextEventId);
            if (fragment->EventId > Unit->ReadEventHighWater) {
                Unit->ReadEventHighWater = fragment->EventId;
            }
            fragment->ByteOffset = byteOffset;
            fragment->DataLength = fragmentLength;
            fragment->Lba = Lba + (byteOffset / sectorSize);
            fragment->BlockCount = fragmentLength / sectorSize;
            fragment->Issued = FALSE;
            fragment->Settled = FALSE;

            InsertTailList(&Unit->PendingReadList, &fragment->Link);
            byteOffset += fragmentLength;
        }

        Unit->Reads += fragmentCount;
        Unit->UnissuedReads += fragmentCount;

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
        if (Unit->Reads > 0) {
            Unit->Reads--;
        }

        job = fragment->Owner;
        if (NT_SUCCESS(job->FirstStatus)) {
            job->FirstStatus = Status;
        }
        job->Outstanding--;
        if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
            job->Done = TRUE;
            InsertTailList(DoneJobs, &job->DoneLink);
        }
    }

    Unit->UnissuedReads = 0;
}
