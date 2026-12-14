/*++
    queue/write/write.c - 写请求受理、切片、排水（填槽）与清扫。

    一个 WRITE SRB 一个 EventId。切片大小在第一次填槽时确定：取装得下这一
    片的最小已投批的载荷容量，向下取整到扇区；之后该请求固定用这个步长。
--*/

#include "../../core/defs.h"

typedef struct _YD_FILL_INFO {
    YD_WRITE_BATCH *Batch;
    YD_WRITE_JOB *Job;
    ULONG SectorSize;           /* 锁内快照：槽头的 LBA 换算不能读已清零的单元几何 */
    ULONG SlotIndex;
    ULONG Seq;
    ULONG ByteOffset;
    ULONG Length;
} YD_FILL_INFO;

/* 把已完成的写事件填好 Status 并挂到确认队列。Remaining 只统计已发出的 seq；
   未发出的分片不会再发，不需要等。位图在所有已发分片都消费完之前保留，用来
   验证迟到的 ack 且不重复消费。记录在写作业提交时已经预分配，这里只填入并
   移交所有权，不会再失败。调用方持有 Unit->Lock。 */
static
VOID
YdWriteQueueCloseLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job)
{
    YD_WRITE_CLOSE *close = Job->Close;
    ULONG remaining;
    NTSTATUS status;

    NT_ASSERT(close != NULL);

    remaining = (Job->NextIssueSeq > Job->AckedSeqCount)
        ? (Job->NextIssueSeq - Job->AckedSeqCount)
        : 0;

    /*
     * 终态只按驱动自己的记账给：SRB 成功、所有已发分片都成功 ack、且全部
     * seq 都已发出才算成功；否则失败。FinalStatus 是第一个真实失败（分片
     * ack 的 IoStatus 或拆除/取消给的状态），未发完则按取消。
     */
    if (!NT_SUCCESS(Job->FinalStatus)) {
        status = Job->FinalStatus;
    } else if ((Job->TotalSeq == 0) ||
               (Job->NextIssueSeq < Job->TotalSeq) ||
               (Job->AckedCount < Job->NextIssueSeq)) {
        status = STATUS_CANCELLED;
    } else {
        status = STATUS_SUCCESS;
    }

    close->EventId = Job->EventId;
    close->Status = status;
    close->Remaining = remaining;
    if ((remaining != 0) && (Job->AckBitmap != NULL)) {
        close->AckBitmap = Job->AckBitmap;
        close->AckBits = Job->NextIssueSeq;
        Job->AckBitmap = NULL;
    }
    Job->Close = NULL;

    InsertTailList(&Unit->WriteCloseList, &close->Link);
}

VOID
YdWriteCloseFillLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PYUMEDISK_WRITE_BATCH_RESULT Result)
{
    ULONG count = 0;
    PLIST_ENTRY entry = Unit->WriteCloseList.Flink;

    Result->ClosedCount = 0;
    Result->Reserved3 = 0;

    while ((entry != &Unit->WriteCloseList) &&
           (count < YUMEDISK_WRITE_BATCH_MAX_CLOSED)) {
        YD_WRITE_CLOSE *close =
            CONTAINING_RECORD(entry, YD_WRITE_CLOSE, Link);
        PLIST_ENTRY next = entry->Flink;

        if (close->Remaining == 0) {
            RemoveEntryList(&close->Link);
            Result->Closed[count].EventId = close->EventId;
            Result->Closed[count].Status = (INT32)close->Status;
            Result->Closed[count].Reserved = 0;
            count++;
            if (close->AckBitmap != NULL) {
                YdFree(close->AckBitmap);
            }
            YdFree(close);
        }
        entry = next;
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

        if (close->AckBitmap != NULL) {
            YdFree(close->AckBitmap);
        }
        YdFree(close);
    }
}

BOOLEAN
YdWriteMaybeCompleteLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    if (Job->Queued || Job->Completed) {
        return FALSE;
    }
    if ((Job->DrainFragments != 0) || (Job->DirectCopiesPending != 0)) {
        return FALSE;
    }
    if (NT_SUCCESS(Job->FinalStatus)) {
        if ((Job->TotalSeq == 0) || (Job->AckedCount != Job->TotalSeq)) {
            return FALSE;
        }
    }

    Job->Completed = TRUE;
    InsertTailList(DoneJobs, &Job->DoneLink);

    /*
     * Writes counts original WRITE SRBs that have not reached their
     * completion decision. Drop it here, under Unit->Lock, at the point
     * DrainFragments and DirectCopiesPending are zero: no lock-external copy
     * can touch the unit or the job afterwards. YdWriteCompleteJob only
     * completes the SRB.
     */
    if (Unit->Writes > 0) {
        Unit->Writes--;
    }

    /*
     * The original SRB is done. The event only becomes confirmable once every
     * fragment already sent has been consumed; whatever was never sent will
     * not be sent, because the job is no longer queued.
     */
    YdWriteQueueCloseLocked(Unit, Job);
    return TRUE;
}

VOID
YdWriteCompleteJob(
    _Inout_ YD_WRITE_JOB *Job)
{
    YD_UNIT *unit = Job->Unit;

    /*
     * Writes already dropped when the job entered DoneJobs. This path only
     * completes the SRB and frees the job.
     */
    YdSrbComplete(unit->Adapter, Job->Srb, Job->FinalStatus);
    if (Job->AckBitmap != NULL) {
        YdFree(Job->AckBitmap);
    }
    /* 未完成即被释放（没有事件终态可送）：预分配的确认项一起回收。 */
    if (Job->Close != NULL) {
        YdFree(Job->Close);
    }
    YdFree(Job);
}

VOID
YdWriteCompleteJobs(
    _Inout_ PLIST_ENTRY Done)
{
    YD_UNIT *unit = NULL;

    while (!IsListEmpty(Done)) {
        PLIST_ENTRY entry = RemoveHeadList(Done);
        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, DoneLink);

        if (unit == NULL) {
            unit = job->Unit;
        }
        YdWriteCompleteJob(job);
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

        if (!job->Queued || job->Completed) {
            continue;
        }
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

        if (job->FillBatchId != 0) {
            for (batchEntry = Unit->PostedWriteBatches.Flink;
                 batchEntry != &Unit->PostedWriteBatches;
                 batchEntry = batchEntry->Flink) {

                YD_WRITE_BATCH *batch = CONTAINING_RECORD(batchEntry, YD_WRITE_BATCH, Link);
                ULONG capacity;

                if (batch->BatchId != job->FillBatchId) {
                    continue;
                }
                if (batch->Retired || batch->CancelRequested ||
                    (batch->NextSlot >= batch->SlotCount)) {
                    break;
                }
                capacity = YdRoundDownSector(batch->PayloadCapacity, Unit->SectorSize);
                if ((capacity == 0) ||
                    ((job->PayloadBytes != 0) && (job->PayloadBytes > capacity))) {
                    break;
                }
                chosen = batch;
                chosenCapacity = capacity;
                break;
            }
        }

        if (chosen == NULL) {
            for (batchEntry = Unit->PostedWriteBatches.Flink;
                 batchEntry != &Unit->PostedWriteBatches;
                 batchEntry = batchEntry->Flink) {

                YD_WRITE_BATCH *batch = CONTAINING_RECORD(batchEntry, YD_WRITE_BATCH, Link);
                ULONG capacity;

                if (batch->Retired || batch->CancelRequested ||
                    (batch->NextSlot >= batch->SlotCount)) {
                    continue;
                }

                capacity = YdRoundDownSector(batch->PayloadCapacity, Unit->SectorSize);
                if (capacity == 0) {
                    continue;
                }
                if ((job->PayloadBytes != 0) && (job->PayloadBytes > capacity)) {
                    continue;
                }

                if (capacity >= remaining) {
                    if ((chosen == NULL) || (capacity < chosenCapacity)) {
                        chosen = batch;
                        chosenCapacity = capacity;
                    }
                }
                if ((largest == NULL) || (capacity > largestCapacity)) {
                    largest = batch;
                    largestCapacity = capacity;
                }
            }

            if (chosen == NULL) {
                chosen = largest;
                chosenCapacity = largestCapacity;
            }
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
            job->TotalSeq = (job->TotalBytes + stride - 1) / stride;
        }

        Info->Batch = chosen;
        Info->Job = job;
        Info->SectorSize = Unit->SectorSize;
        Info->SlotIndex = chosen->NextSlot;
        Info->Seq = job->NextIssueSeq;
        Info->ByteOffset = byteOffset;
        Info->Length = length;

        chosen->NextSlot++;
        if (chosen->NextSlot >= chosen->SlotCount) {
            chosen->PendingAtFull = Unit->Writes;
        }
        chosen->InFlight++;
        job->DrainFragments++;
        job->NextIssueSeq++;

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
        if (info.Batch->InFlight > 0) {
            info.Batch->InFlight--;
        }
        if (info.Job->DrainFragments > 0) {
            info.Job->DrainFragments--;
        }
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

    bits = (Srb->DataTransferLength + sectorSize - 1) / sectorSize;
    bitmapBytes = (bits + 7) / 8;

    job = (YD_WRITE_JOB *)YdAlloc(sizeof(YD_WRITE_JOB), YD_TAG_WRITE);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }
    RtlZeroMemory(job, sizeof(*job));

    job->AckBitmap = (PUCHAR)YdAlloc(bitmapBytes, YD_TAG_BITMAP);
    if (job->AckBitmap == NULL) {
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    /*
     * 确认项在提交时一并分配：事件完成点只做填充与摘链，不再分配，也不会
     * 因为分配失败静默丢掉一条终态（那会让宿主的 staging 永远没有收口）。
     */
    job->Close = (YD_WRITE_CLOSE *)YdAlloc(sizeof(YD_WRITE_CLOSE), YD_TAG_CLOSE);
    if (job->Close == NULL) {
        YdFree(job->AckBitmap);
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }
    RtlZeroMemory(job->Close, sizeof(*job->Close));

    job->AckBits = bits;
    job->Unit = Unit;
    job->Srb = Srb;
    job->Lba = Lba;
    job->TotalBytes = Srb->DataTransferLength;
    job->PayloadBytes = 0;
    job->TotalSeq = 0;
    job->NextIssueSeq = 0;
    job->AckedCount = 0;
    job->DrainFragments = 0;
    job->DirectCopiesPending = 0;
    job->FinalStatus = STATUS_SUCCESS;
    job->Queued = FALSE;
    job->Completed = FALSE;
    InitializeListHead(&job->DoneLink);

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
        InsertTailList(&Unit->PendingWriteList, &job->Link);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!admitted) {
        YdFree(job->AckBitmap);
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
     * 先扫作业再清确认项：作业进入 DoneJobs 时会在 WriteCloseList 上新建
     * YD_WRITE_CLOSE，顺序反过来这些新条目就要等适配器停止才释放。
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

    YdWriteCloseSweepLocked(Unit);

    entry = Unit->PostedWriteBatches.Flink;
    while (entry != &Unit->PostedWriteBatches) {
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        PLIST_ENTRY next = entry->Flink;

        batch->ResultStatus = Status;

        if (batch->InFlight != 0) {
            batch->CancelRequested = TRUE;
        } else if (!batch->Retired) {
            YdWriteRetireBatchLocked(Unit, batch, Status, DoneBatches);
        }

        entry = next;
    }
}
