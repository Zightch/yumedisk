/*++
    queue/write/ack.c - WRITE_BATCH 的 ack range 结算（含 DIRECT 拷贝）。

    ack 只在锁内确认“这是该 range 的第一次成功结算”，锁外做 DIRECT 拷贝；
    重复 / 过期 / 越界 ack 在锁内被拒绝。单项失败只计入 AckFailureCount。
--*/

#include "../../core/defs.h"

static
BOOLEAN
YdBitTest(
    _In_ const UCHAR *Bitmap,
    _In_ ULONG Index)
{
    return (BOOLEAN)((Bitmap[Index >> 3] & (UCHAR)(1u << (Index & 7u))) != 0);
}

static
VOID
YdBitSet(
    _Inout_ UCHAR *Bitmap,
    _In_ ULONG Index)
{
    Bitmap[Index >> 3] |= (UCHAR)(1u << (Index & 7u));
}

/* 离开 PendingWriteList 的唯一出口。条件与完成条件对齐：全部片段已发出、
   ack 齐全（或已失败）、没有锁外拷贝在飞。 */
static
VOID
YdWriteSettleQueueLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_WRITE_JOB *Job)
{
    if (!Job->Queued || (Job->DirectCopiesPending != 0)) {
        return;
    }

    if (NT_SUCCESS(Job->FinalStatus)) {
        if ((Job->TotalSeq == 0) ||
            (Job->NextIssueSeq < Job->TotalSeq) ||
            (Job->AckedCount < Job->TotalSeq)) {
            return;
        }
    }

    RemoveEntryList(&Job->Link);
    Job->Queued = FALSE;
    if (Unit->Writes > 0) {
        Unit->Writes--;
    }
}

NTSTATUS
YdWriteSettleAck(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Ack,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    YD_WRITE_JOB *job = NULL;
    YD_WRITE_JOB *copyJob = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;
    ULONG end;
    BOOLEAN direct = FALSE;
    BOOLEAN leftPending;
    ULONG64 sourceVa = 0;
    ULONG64 mediaVa = 0;
    ULONG copyLength = 0;

    if ((Ack->EventId == 0) || (Ack->SeqCount == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Ack->SeqBase > MAXULONG - Ack->SeqCount) {
        return STATUS_INVALID_PARAMETER;
    }

    end = Ack->SeqBase + Ack->SeqCount;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    for (entry = Unit->PendingWriteList.Flink;
         entry != &Unit->PendingWriteList;
         entry = entry->Flink) {

        YD_WRITE_JOB *candidate = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        if (candidate->Queued && (candidate->EventId == Ack->EventId)) {
            job = candidate;
            break;
        }
    }

    if (job == NULL) {
        status = (Ack->EventId <= Unit->WriteEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE
            : STATUS_NOT_FOUND;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return status;
    }

    if ((job->TotalSeq == 0) ||
        (end > job->TotalSeq) ||
        (end > job->NextIssueSeq)) {
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return STATUS_INVALID_PARAMETER;
    }

    for (index = Ack->SeqBase; index < end; index++) {
        if (YdBitTest(job->AckBitmap, index)) {
            KeReleaseSpinLock(&Unit->Lock, oldIrql);
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (NT_SUCCESS(Ack->IoStatus)) {
        if ((Ack->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0) {
            if ((Ack->SourceVa == 0) ||
                (Ack->MediaVa == 0) ||
                (Ack->DataLength == 0) ||
                (Ack->DataLength > YD_DIRECT_COPY_MAX)) {
                KeReleaseSpinLock(&Unit->Lock, oldIrql);
                return STATUS_INVALID_PARAMETER;
            }
            direct = TRUE;
            sourceVa = Ack->SourceVa;
            mediaVa = Ack->MediaVa;
            copyLength = Ack->DataLength;
        }

        for (index = Ack->SeqBase; index < end; index++) {
            YdBitSet(job->AckBitmap, index);
        }
        job->AckedCount += Ack->SeqCount;

        if (direct) {
            job->DirectCopiesPending++;
            Unit->Copies++;
        }

        YdWriteSettleQueueLocked(Unit, job);
    } else {
        if (NT_SUCCESS(job->FinalStatus)) {
            job->FinalStatus = Ack->IoStatus;
        }
        YdWriteSettleQueueLocked(Unit, job);
    }

    YdWriteMaybeCompleteLocked(Unit, job, DoneJobs);

    if (direct) {
        copyJob = job;
    }

    leftPending = !job->Queued;

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (leftPending) {
        YdUnitSignalProgress(Unit);
    }

    if (copyJob == NULL) {
        return status;
    }

    __try {
        RtlCopyMemory((PVOID)(ULONG_PTR)mediaVa,
                      (PVOID)(ULONG_PTR)sourceVa,
                      copyLength);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_INVALID_USER_BUFFER;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (!NT_SUCCESS(status) && NT_SUCCESS(copyJob->FinalStatus)) {
        /* 锁外拷贝失败：位图已经记入，但数据没有进介质。整笔写改判失败。 */
        copyJob->FinalStatus = status;
    }

    if (copyJob->DirectCopiesPending > 0) {
        copyJob->DirectCopiesPending--;
    }
    if (Unit->Copies > 0) {
        Unit->Copies--;
    }

    YdWriteSettleQueueLocked(Unit, copyJob);
    YdWriteMaybeCompleteLocked(Unit, copyJob, DoneJobs);

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdUnitSignalProgress(Unit);

    return status;
}
