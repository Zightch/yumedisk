/*++
    queue/write/write.c - 写请求受理、切片、排水（填槽）与清扫。

    一个 WRITE SRB 一个 EventId。切片大小在第一次填槽时确定：取装得下这一
    片的最小已投批的载荷容量，向下取整到扇区；之后该请求固定用这个步长。
--*/

#include "../../core/memory.h"
#include "../../scsi/sense.h"
#include "../../unit/unit.h"
#include "../batch/shared.h"
#include "write.h"

#define YD_TAG_CLOSE            'KdsY'
#define YD_TAG_WRITE            'WdsY'

typedef struct _YD_FILL_INFO {
    YD_WRITE_BATCH *Batch;
    YD_WRITE_JOB *Job;
    ULONG SectorSize;           /* 锁内快照：槽头的 LBA 换算不能读已清零的单元几何 */
    ULONG SlotIndex;
    ULONG Seq;
    ULONG ByteOffset;
    ULONG Length;
} YD_FILL_INFO;

/* 只有发过分片的事件才需要终态。终态和 SRB 共用同一个完成决定。 */
static VOID
YdWriteQueueCloseLocked(_Inout_ YD_UNIT *Unit, _Inout_ YD_WRITE_JOB *Job)
{
    YD_WRITE_CLOSE *close = Job->Close;

    NT_ASSERT(close != NULL);
    Job->Close = NULL;
    if (Job->NextIssueSeq == 0) {
        YdFree(close);
        return;
    }
    close->EventId = Job->EventId;
    close->Status = Job->FinalStatus;
    InsertTailList(&Unit->WriteCloseList, &close->Link);
}

/* 交付所有已入队的确认项；一次结果的容量有上限，其余顺延到后续结果。 */
VOID
YdWriteCloseFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result)
{
    ULONG count = 0;
    Result->Reserved3 = 0;

    while (!IsListEmpty(&Unit->WriteCloseList) &&
           (count < YUMEDISK_WRITE_BATCH_MAX_CLOSED)) {
        PLIST_ENTRY entry = RemoveHeadList(&Unit->WriteCloseList);
        YD_WRITE_CLOSE *close =
            CONTAINING_RECORD(entry, YD_WRITE_CLOSE, Link);

        Result->Closed[count].EventId = close->EventId;
        Result->Closed[count].Status = (INT32)close->Status;
        Result->Closed[count].Reserved = 0;
        count++;
        YdFree(close);
    }

    Result->ClosedCount = count;
}

VOID
YdWriteCloseSweepLocked(
    _Inout_ YD_UNIT *Unit)
{
    while (!IsListEmpty(&Unit->WriteCloseList)) {
        PLIST_ENTRY entry = RemoveHeadList(&Unit->WriteCloseList);
        YD_WRITE_CLOSE *close =
            CONTAINING_RECORD(entry, YD_WRITE_CLOSE, Link);

        YdFree(close);
    }
}

/* 只有队列或锁外拷贝仍持有的作业能到此。最后一个持有者把 Link 移入 DoneJobs。
   拆除可以提前摘链，但不能越过任一种锁外拷贝。 */
VOID
YdWriteMaybeCompleteLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    if (!NT_SUCCESS(Job->FinalStatus) && Job->WaitingForSlot) {
        NT_ASSERT(Unit->UnissuedWrites != 0);
        Unit->UnissuedWrites--;
        Job->WaitingForSlot = FALSE;
    }
    if (Job->DirectCopiesPending != 0) {
        return;
    }
    if (NT_SUCCESS(Job->FinalStatus) &&
        ((Job->TotalSeq == 0) || (Job->AckedCount != Job->TotalSeq))) {
        return;
    }
    if (Job->Queued) {
        RemoveEntryList(&Job->Link);
        Job->Queued = FALSE;
    }
    if (Job->DrainFragments != 0) {
        return;
    }

    NT_ASSERT(Unit->Writes > 0);
    Unit->Writes--;
    YdWriteQueueCloseLocked(Unit, Job);
    InsertTailList(DoneJobs, &Job->Link);
}

VOID
YdWriteCompleteJobs(
    _Inout_ PLIST_ENTRY Done)
{
    YD_UNIT *unit = NULL;

    while (!IsListEmpty(Done)) {
        PLIST_ENTRY entry = RemoveHeadList(Done);
        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);
        unit = job->Unit;
        NT_ASSERT(job->Close == NULL);
        YdSrbComplete(unit->Adapter, job->Srb, job->FinalStatus);
        YdFree(job);
    }

    if (unit != NULL) {
        YdUnitSignalProgress(unit);
    }
}

/* ------------------------------------------------------------------ */
/* 填槽                                                                */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdPickFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Out_ YD_FILL_INFO *Info)
{
    PLIST_ENTRY jobEntry;

    for (jobEntry = Unit->PendingWriteList.Flink;
         jobEntry != &Unit->PendingWriteList;
         jobEntry = jobEntry->Flink) {

        YD_WRITE_JOB *job = CONTAINING_RECORD(jobEntry, YD_WRITE_JOB, Link);
        PLIST_ENTRY batchEntry;
        YD_WRITE_BATCH *chosen = NULL;
        ULONG chosenCapacity = 0;
        YD_WRITE_BATCH *largest = NULL;
        ULONG largestCapacity = 0;
        ULONG64 remaining;
        ULONG stride;
        ULONG byteOffset;
        ULONG length;

        NT_ASSERT(job->Queued);
        if (!NT_SUCCESS(job->FinalStatus)) {
            continue;
        }
        if ((job->TotalSeq != 0) && (job->NextIssueSeq >= job->TotalSeq)) {
            continue;
        }

        if (job->PayloadBytes != 0) {
            byteOffset = job->NextIssueSeq * job->PayloadBytes;
            remaining = (byteOffset < job->TotalBytes)
                ? ((ULONG64)job->TotalBytes - byteOffset)
                : 0;
        } else {
            remaining = job->TotalBytes;
        }
        if (remaining == 0) {
            continue;
        }

        /* 优先续填原批；否则选能装下余量的最小槽，装不下时选最大槽。 */
        for (batchEntry = Unit->PostedWriteBatches.Flink;
             batchEntry != &Unit->PostedWriteBatches;
             batchEntry = batchEntry->Flink) {
            YD_WRITE_BATCH *batch = CONTAINING_RECORD(batchEntry, YD_WRITE_BATCH, Link);
            ULONG capacity;

            if (batch->CancelRequested || batch->NextSlot >= batch->SlotCount) {
                continue;
            }
            capacity = batch->PayloadCapacity;
            if (capacity == 0 || capacity < job->PayloadBytes) {
                continue;
            }
            if (batch->BatchId == job->FillBatchId) {
                chosen = batch;
                chosenCapacity = capacity;
                break;
            }
            if (capacity >= remaining && (chosen == NULL || capacity < chosenCapacity)) {
                chosen = batch;
                chosenCapacity = capacity;
            }
            if (capacity > largestCapacity) {
                largest = batch;
                largestCapacity = capacity;
            }
        }
        if (chosen == NULL) {
            chosen = largest;
            chosenCapacity = largestCapacity;
        }
        if ((chosen == NULL) || (chosenCapacity == 0)) {
            continue;
        }
        job->FillBatchId = chosen->BatchId;

        stride = (job->PayloadBytes != 0) ? job->PayloadBytes : chosenCapacity;
        byteOffset = job->NextIssueSeq * stride;
        if (byteOffset >= job->TotalBytes) {
            continue;
        }

        length = stride;
        if (length > job->TotalBytes - byteOffset) {
            length = job->TotalBytes - byteOffset;
        }

        if (job->PayloadBytes == 0) {
            job->PayloadBytes = stride;
            job->TotalSeq = 1 + (job->TotalBytes - 1) / stride;
        }

        Info->Batch = chosen;
        Info->Job = job;
        Info->SectorSize = Unit->SectorSize;
        Info->SlotIndex = chosen->NextSlot;
        Info->Seq = job->NextIssueSeq;
        Info->ByteOffset = byteOffset;
        Info->Length = length;

        chosen->NextSlot++;
        chosen->InFlight++;
        job->DrainFragments++;
        if (++job->NextIssueSeq == job->TotalSeq) {
            NT_ASSERT(Unit->UnissuedWrites != 0 && job->WaitingForSlot);
            Unit->UnissuedWrites--;
            job->WaitingForSlot = FALSE;
        }

        return TRUE;
    }

    return FALSE;
}

/* 锁外：写槽头 + 拷 payload。批缓冲是 KMDF 给的系统映射。扇区大小取填槽
   时在锁内的快照，拆除把 Unit->SectorSize 清 0 后这里不能再读它。 */
static
VOID
YdCopyWriteSlot(
    _In_ const YD_FILL_INFO *Info)
{
    PYUMEDISK_WRITE_SLOT_HEADER header;

    header = (PYUMEDISK_WRITE_SLOT_HEADER)YdWriteSlotAddress(Info->Batch, Info->SlotIndex);

    header->EventId = Info->Job->EventId;
    header->Seq = Info->Seq;
    header->TotalSeq = Info->Job->TotalSeq;
    header->DiskHandle = Info->Job->Unit->DiskHandle;
    header->Reserved0 = 0;
    header->Lba = Info->Job->Lba + (Info->ByteOffset / Info->SectorSize);
    header->ByteOffsetInWrite = Info->ByteOffset;
    header->DataLength = Info->Length;
    header->Flags = 0;
    header->Reserved1 = 0;

    RtlCopyMemory(header->Data,
                  (PUCHAR)Info->Job->Srb->DataBuffer + Info->ByteOffset,
                  Info->Length);
}

VOID
YdWriteDrain(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    for (;;) {
        YD_FILL_INFO info;
        KIRQL oldIrql;

        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        if (!YdPickFillLocked(Unit, &info)) {
            KeReleaseSpinLock(&Unit->Lock, oldIrql);
            break;
        }
        KeReleaseSpinLock(&Unit->Lock, oldIrql);

        YdCopyWriteSlot(&info);

        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        NT_ASSERT((info.Batch->InFlight > 0) && (info.Job->DrainFragments > 0));
        info.Batch->InFlight--;
        info.Job->DrainFragments--;
        YdWriteCheckRetireBatchLocked(Unit, info.Batch, DoneBatches);
        YdWriteMaybeCompleteLocked(Unit, info.Job, DoneJobs);
        KeReleaseSpinLock(&Unit->Lock, oldIrql);

        /* 每个排水片段落地都可能改变 flush / 拆除的谓词。 */
        YdUnitSignalProgress(Unit);
    }
}

/* ------------------------------------------------------------------ */
/* 验收                                                                */
/* ------------------------------------------------------------------ */

BOOLEAN
YdWriteQueue(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba)
{
    YD_WRITE_JOB *job;
    ULONG sectorSize;
    ULONG bits;
    ULONG bitmapBytes;
    KIRQL oldIrql;
    LIST_ENTRY doneBatches;
    LIST_ENTRY doneJobs;
    BOOLEAN admitted = FALSE;
    BOOLEAN rejectSense = FALSE;
    UCHAR senseKey = 0;
    UCHAR asc = 0;
    UCHAR ascq = 0;
    NTSTATUS reject = STATUS_SUCCESS;

    InitializeListHead(&doneBatches);
    InitializeListHead(&doneJobs);

    if (Srb->DataTransferLength == 0) {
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

    bits = 1 + (Srb->DataTransferLength - 1) / sectorSize;
    bitmapBytes = 1 + (bits - 1) / 8;

    /* 位图与作业同寿命；close 可能晚于作业交付，必须独立分配。 */
    job = (YD_WRITE_JOB *)YdAlloc(sizeof(*job) + bitmapBytes - 1, YD_TAG_WRITE);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }
    RtlZeroMemory(job, sizeof(*job) + bitmapBytes - 1);
    job->Close = (YD_WRITE_CLOSE *)YdAlloc(sizeof(YD_WRITE_CLOSE), YD_TAG_CLOSE);
    if (job->Close == NULL) {
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    job->Unit = Unit;
    job->Srb = Srb;
    job->Lba = Lba;
    job->TotalBytes = Srb->DataTransferLength;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State != YdUnitReady) ||
        !Unit->MediaPresent ||
        (Unit->Mode != YdPathSlot)) {
        reject = STATUS_DEVICE_NOT_READY;
    } else if (Unit->EjectPending) {
        rejectSense = TRUE;
        senseKey = 0x0B;
        asc = 0x00;
        ascq = 0x00;
    } else if (Unit->ReadOnly) {
        rejectSense = TRUE;
        senseKey = 0x07;
        asc = 0x27;
        ascq = 0x00;
    } else if (Unit->SectorSize != sectorSize) {
        reject = STATUS_DEVICE_NOT_READY;
    } else {
        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);
        job->EventId = (ULONG64)InterlockedIncrement64(
            (volatile LONG64 *)&Unit->Adapter->NextEventId);
        if (job->EventId > Unit->WriteEventHighWater) {
            Unit->WriteEventHighWater = job->EventId;
        }
        job->Queued = TRUE;
        Unit->Writes++;
        Unit->UnissuedWrites++;
        job->WaitingForSlot = TRUE;
        InsertTailList(&Unit->PendingWriteList, &job->Link);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!admitted) {
        YdFree(job->Close);
        YdFree(job);
        if (rejectSense) {
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, senseKey, asc, ascq);
        } else {
            YdSrbSetStatus(Srb, reject);
        }
        return FALSE;
    }

    YdWriteDrain(Unit, &doneBatches, &doneJobs);
    YdWriteCompleteBatches(&doneBatches);
    YdWriteCompleteJobs(&doneJobs);

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 拆除 / 取消                                                          */
/* ------------------------------------------------------------------ */

VOID
YdWriteSweepLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    PLIST_ENTRY entry;

    /*
     * 只扫作业和已投批。作业进入 DoneJobs 时会在 WriteCloseList 上新建
     * close；这些 close 必须活到调用方锁外执行 YdWriteCompleteBatches，
     * 由它写进批结果再释放。残余 close 由拆除路径的 YdWriteCloseSweepLocked
     * 收。
     */
    while (!IsListEmpty(&Unit->PendingWriteList)) {
        YD_WRITE_JOB *job;

        entry = RemoveHeadList(&Unit->PendingWriteList);
        job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        job->Queued = FALSE;
        if (NT_SUCCESS(job->FinalStatus)) {
            job->FinalStatus = Status;
        }
        YdWriteMaybeCompleteLocked(Unit, job, DoneJobs);
    }

    entry = Unit->PostedWriteBatches.Flink;
    while (entry != &Unit->PostedWriteBatches) {
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        PLIST_ENTRY next = entry->Flink;

        batch->CancelRequested = TRUE;
        YdWriteCheckRetireBatchLocked(Unit, batch, DoneBatches);

        entry = next;
    }
}
