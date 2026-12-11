/*++
    queue/write/write.c - 写请求受理、切片、排水（填槽）。

    一个 WRITE SRB 一个 EventId。切片大小在第一次填槽时确定：取“装得下这一片
    的最小已投批”的载荷容量，向下取整到扇区；之后该请求固定用这个步长。
    排水片段在锁外把 SRB 数据拷进应用批缓冲，并为这次拷贝持有一份请求引用
    （DrainFragments），原始 SRB 只在 DrainFragments 与 DirectCopiesPending
    都为 0、且全部 seq 被 ack 之后完成。
--*/

#include "../../core/defs.h"

typedef struct _YD_FILL_INFO {
    YD_WRITE_BATCH *Batch;
    YD_WRITE_JOB *Job;
    ULONG SlotIndex;
    ULONG Seq;
    ULONG ByteOffset;
    ULONG Length;
} YD_FILL_INFO;

VOID
YdWriteCompleteJob(
    _Inout_ YD_WRITE_JOB *Job)
{
    YdSrbComplete(Job->Target->Adapter, Job->Srb, Job->FinalStatus);
    if (Job->AckBitmap != NULL) {
        YdFree(Job->AckBitmap);
    }
    YdFree(Job);
}

VOID
YdWriteCompleteJobs(
    _Inout_ PLIST_ENTRY Done)
{
    YD_TARGET *target = NULL;

    while (!IsListEmpty(Done)) {
        PLIST_ENTRY entry = RemoveHeadList(Done);
        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, DoneLink);

        if (target == NULL) {
            target = job->Target;
        }
        YdWriteCompleteJob(job);
    }

    /* 拆除 / reset 的清扫也在锁外经由这里收回写请求：PendingWriteList 已经
       改变，flush / reset 屏障的等待方需要一次复查。 */
    if (target != NULL) {
        YdStateSignalProgress(target);
    }
}

/* 写请求完成条件（契约 §6.3）：全部 seq 被 ack（或失败）+ 没有锁外副本 + 没有排水片段。 */
static
BOOLEAN
YdWriteCanCompleteLocked(
    _In_ const YD_WRITE_JOB *Job)
{
    if (Job->Queued || Job->Completed) {
        return FALSE;
    }
    if ((Job->DrainFragments != 0) || (Job->DirectCopiesPending != 0)) {
        return FALSE;
    }
    if (!NT_SUCCESS(Job->FinalStatus)) {
        return TRUE;
    }
    return (Job->TotalSeq != 0) && (Job->AckedCount == Job->TotalSeq);
}

VOID
YdWriteMaybeCompleteLocked(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_WRITE_JOB *Job,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    UNREFERENCED_PARAMETER(Target);

    if (YdWriteCanCompleteLocked(Job)) {
        Job->Completed = TRUE;
        InsertTailList(DoneJobs, &Job->DoneLink);
    }
}

/* ------------------------------------------------------------------ */
/* 填槽                                                                */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdPickFillLocked(
    _Inout_ YD_TARGET *Target,
    _Out_ YD_FILL_INFO *Info)
{
    PLIST_ENTRY jobEntry;

    /* 每一片按"装得下这一片的最小槽"选批：1 MiB 的写落进 1 MiB 大槽一片发完，
       4 KiB 的写落进 64 KiB 小槽。按链表首适会让大写真被小槽切碎，
       每 MiB 多出十几倍的投递/完成往返。 */
    for (jobEntry = Target->Data.PendingWriteList.Flink;
         jobEntry != &Target->Data.PendingWriteList;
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
        /* 已经判失败的请求可能还挂在队列里等锁外拷贝收尾，不能再给它填槽。 */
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

        /* 同一个写请求在填满当前批之前保持使用它：一笔写不被稀释到多套小批里，
           批也不会因为每片重新挑选而被别的请求插队。批被取消/收走时找不到它，
           自然回落到下面的选择。 */
        if (job->FillBatchId != 0) {
            for (batchEntry = Target->Data.PostedWriteBatches.Flink;
                 batchEntry != &Target->Data.PostedWriteBatches;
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
                capacity = YdRoundDownSector(batch->PayloadCapacity, Target->SectorSize);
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
            for (batchEntry = Target->Data.PostedWriteBatches.Flink;
                 batchEntry != &Target->Data.PostedWriteBatches;
                 batchEntry = batchEntry->Flink) {

                YD_WRITE_BATCH *batch = CONTAINING_RECORD(batchEntry, YD_WRITE_BATCH, Link);
                ULONG capacity;

                if (batch->Retired || batch->CancelRequested ||
                    (batch->NextSlot >= batch->SlotCount)) {
                    continue;
                }

                capacity = YdRoundDownSector(batch->PayloadCapacity, Target->SectorSize);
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
        Info->SlotIndex = chosen->NextSlot;
        Info->Seq = job->NextIssueSeq;
        Info->ByteOffset = byteOffset;
        Info->Length = length;

        chosen->NextSlot++;
        if (chosen->NextSlot >= chosen->SlotCount) {
            /* AIMD 回升要知道“填满时”的积压；retire 时再读会被后续 ack
               清空，批永远长不回去。与 alpha6.2 的 PendingAtFull 一致。 */
            chosen->PendingAtFull = Target->Data.Writes;
        }
        chosen->InFlight++;
        job->DrainFragments++;
        Target->Data.Drains++;
        job->NextIssueSeq++;

        return TRUE;
    }

    return FALSE;
}

/* 锁外：写槽头 + 拷 payload。批缓冲是 KMDF 给的系统映射。 */
static
VOID
YdCopyWriteSlot(
    _In_ const YD_FILL_INFO *Info,
    _In_ ULONG TargetId,
    _In_ ULONG SectorSize)
{
    PUCHAR slotBase;
    PYUMEDISK_WRITE_SLOT_HEADER header;

    slotBase = (PUCHAR)(ULONG_PTR)
        (Info->Batch->ResultVa + YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
         ((ULONG64)Info->SlotIndex * Info->Batch->SlotCapacity));

    header = (PYUMEDISK_WRITE_SLOT_HEADER)slotBase;
    header->EventId = Info->Job->EventId;
    header->Seq = Info->Seq;
    header->TotalSeq = Info->Job->TotalSeq;
    header->TargetId = TargetId;
    header->Reserved0 = 0;
    header->Lba = Info->Job->Lba + (Info->ByteOffset / SectorSize);
    header->ByteOffsetInWrite = Info->ByteOffset;
    header->DataLength = Info->Length;
    header->Flags = 0;
    header->Reserved1 = 0;

    RtlCopyMemory(header->Data,
                  (PUCHAR)Info->Job->Srb->DataBuffer + Info->ByteOffset,
                  Info->Length);
}

static
VOID
YdRetireWriteBatchLocked(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_WRITE_BATCH *Batch,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    RemoveEntryList(&Batch->Link);
    Batch->Retired = TRUE;
    Batch->ResultFilled = Batch->NextSlot;
    Batch->ResultPending = (Batch->PendingAtFull != 0u)
        ? Batch->PendingAtFull
        : Target->Data.Writes;
    Batch->ResultStatus = Status;
    InsertTailList(DoneBatches, &Batch->Link);
}

/* 填满 / 冲刷 / 取消 / 拆除的批，由最后一个排水片段收回。 */
static
VOID
YdCheckRetireBatchLocked(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_WRITE_BATCH *Batch,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    if (Batch->Retired || (Batch->InFlight != 0)) {
        return;
    }

    if (Batch->CancelRequested) {
        YdRetireWriteBatchLocked(Target, Batch, Batch->ResultStatus, DoneBatches);
    } else if (Batch->NextSlot >= Batch->SlotCount) {
        YdRetireWriteBatchLocked(Target, Batch, STATUS_SUCCESS, DoneBatches);
    } else if (Batch->FlushRequested && (Batch->NextSlot > 0)) {
        YdRetireWriteBatchLocked(Target, Batch, Batch->ResultStatus, DoneBatches);
    }
}

VOID
YdWriteDrain(
    _Inout_ YD_TARGET *Target,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    for (;;) {
        YD_FILL_INFO info;
        KIRQL oldIrql;
        BOOLEAN drained;

        KeAcquireSpinLock(&Target->Lock, &oldIrql);
        if (!YdPickFillLocked(Target, &info)) {
            KeReleaseSpinLock(&Target->Lock, oldIrql);
            break;
        }
        KeReleaseSpinLock(&Target->Lock, oldIrql);

        YD_TRACE_ARG2("WR:fill", info.Job->NextIssueSeq, info.Batch->NextSlot);

        YdCopyWriteSlot(&info, Target->Index, Target->SectorSize);

        YD_TRACE_ON("WR:copy");

        KeAcquireSpinLock(&Target->Lock, &oldIrql);
        if (info.Batch->InFlight > 0) {
            info.Batch->InFlight--;
        }
        if (info.Job->DrainFragments > 0) {
            info.Job->DrainFragments--;
        }
        if (Target->Data.Drains > 0) {
            Target->Data.Drains--;
        }
        drained = (Target->Data.Drains == 0);
        YdCheckRetireBatchLocked(Target, info.Batch, DoneBatches);
        YdWriteMaybeCompleteLocked(Target, info.Job, DoneJobs);
        KeReleaseSpinLock(&Target->Lock, oldIrql);

        /* Drains 归零是 flush / reset 屏障谓词的一部分：锁外报告一次。 */
        if (drained) {
            YdStateSignalProgress(Target);
        }
    }

    /* 排水片段落地后可能把在飞计数降到零：报告给控制器，由它决定拆除。 */
    YdDataMaybeTerminate(Target);
}

/* 批的 owner 在锁外完成：先写结果头，再回调。 */
VOID
YdWriteCompleteBatches(
    _Inout_ PLIST_ENTRY Done)
{
    while (!IsListEmpty(Done)) {
        PLIST_ENTRY entry = RemoveHeadList(Done);
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        PYUMEDISK_WRITE_BATCH_RESULT result =
            (PYUMEDISK_WRITE_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;

        result->FilledCount = batch->ResultFilled;
        result->PendingWriteCount = batch->ResultPending;
        result->AckFailureCount = batch->AckFailureCount;
        result->AckFailureStatus = batch->AckFailureStatus;
        result->AckGoneBitmap = batch->AckGoneBitmap;

        if (batch->CompletionRoutine != 0) {
            PYUMEDISK_CONTROL_COMPLETE_ROUTINE routine =
                (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)batch->CompletionRoutine;
            routine(batch->CompletionContext, batch->Token, batch->ResultStatus);
        }

        YdFree(batch);
    }
}

/* ------------------------------------------------------------------ */
/* 受理                                                                */
/* ------------------------------------------------------------------ */

BOOLEAN
YdWriteQueue(
    _Inout_ YD_TARGET *Target,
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

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    sectorSize = Target->SectorSize;
    KeReleaseSpinLock(&Target->Lock, oldIrql);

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

    job->AckBits = bits;
    job->Target = Target;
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

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if ((Target->Lifecycle != YdLifecycleReady) || !Target->Configured) {
        reject = STATUS_DEVICE_NOT_READY;
    } else if (Target->EjectPending) {
        /* 弹出等待期间的新写（契约 §7.8）：ABORTED COMMAND，避免 classpnp
           摘设备或重试。CDB 层预检过，但预检与受理之间可能已经开始弹出。 */
        rejectSense = TRUE;
        senseKey = 0x0B;
        asc = 0x00;
        ascq = 0x00;
    } else if (Target->ReadOnly) {
        rejectSense = TRUE;
        senseKey = 0x07;
        asc = 0x27;
        ascq = 0x00;
    } else if (Target->SectorSize != sectorSize) {
        reject = STATUS_DEVICE_NOT_READY;
    } else {
        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);
        job->EventId =
            (ULONG64)InterlockedIncrement64((volatile LONG64 *)&Target->Adapter->NextEventId);
        if (job->EventId > Target->WriteEventHighWater) {
            Target->WriteEventHighWater = job->EventId;
        }
        job->Queued = TRUE;
        Target->Data.Writes++;
        InsertTailList(&Target->Data.PendingWriteList, &job->Link);
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YD_TRACE_ARG2("WR:q", admitted, (ULONG)reject);

    if (!admitted) {
        YdFree(job->AckBitmap);
        YdFree(job);
        if (rejectSense) {
            YdSrbFailSense(Srb, SRB_STATUS_ERROR, senseKey, asc, ascq);
        } else {
            YdSrbSetStatus(Srb, reject);
        }
        return FALSE;
    }

    YdWriteDrain(Target, &doneBatches, &doneJobs);
    YdWriteCompleteBatches(&doneBatches);
    YdWriteCompleteJobs(&doneJobs);

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 拆除 / 取消                                                          */
/* ------------------------------------------------------------------ */

VOID
YdWriteSweepLocked(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    PLIST_ENTRY entry;

    /* 写请求：离开 PendingWrites。还有排水片段 / DIRECT 拷贝的，由最后一个持有者完成。 */
    while (!IsListEmpty(&Target->Data.PendingWriteList)) {
        entry = RemoveHeadList(&Target->Data.PendingWriteList);
        {
            YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

            job->Queued = FALSE;
            if (Target->Data.Writes > 0) {
                Target->Data.Writes--;
            }
            if (NT_SUCCESS(job->FinalStatus)) {
                job->FinalStatus = Status;
            }
            YdWriteMaybeCompleteLocked(Target, job, DoneJobs);
        }
    }

    /* 写批：InFlight != 0 的只置取消，等最后一个排水片段收回。 */
    entry = Target->Data.PostedWriteBatches.Flink;
    while (entry != &Target->Data.PostedWriteBatches) {
        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);
        PLIST_ENTRY next = entry->Flink;

        batch->ResultStatus = Status;

        if (batch->InFlight != 0) {
            batch->CancelRequested = TRUE;
        } else if (!batch->Retired) {
            YdRetireWriteBatchLocked(Target, batch, Status, DoneBatches);
        }

        entry = next;
    }
}

BOOLEAN
YdWriteBatchCancelLocked(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status,
    _Inout_ PLIST_ENTRY DoneBatches)
{
    PLIST_ENTRY entry;

    for (entry = Target->Data.PostedWriteBatches.Flink;
         entry != &Target->Data.PostedWriteBatches;
         entry = entry->Flink) {

        YD_WRITE_BATCH *batch = CONTAINING_RECORD(entry, YD_WRITE_BATCH, Link);

        if (batch->BatchId != BatchId) {
            continue;
        }

        if (batch->InFlight != 0) {
            /* payload 还在锁外写：只置取消，由最后一个排水片段完成。 */
            batch->CancelRequested = TRUE;
            batch->ResultStatus = Status;
        } else {
            YdRetireWriteBatchLocked(Target, batch, Status, DoneBatches);
        }
        return TRUE;
    }

    return FALSE;
}

BOOLEAN
YdWriteCancelBatch(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG64 BatchId,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    LIST_ENTRY done;
    BOOLEAN found;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    found = YdWriteBatchCancelLocked(Target, BatchId, Status, &done);
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdWriteCompleteBatches(&done);
    return found;
}
