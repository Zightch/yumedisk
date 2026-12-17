/*++
    queue/write/ack.c - WRITE_BATCH 的 ack range 结算（含 DIRECT 拷贝）。

    ack 只在锁内确认“这是该 range 的第一次成功结算”，锁外做 DIRECT 拷贝；
    重复 / 过期 / 越界 ack 在锁内被拒绝。逐项完成码由提交方按返回状态填写，
    这里不聚合失败。
--*/

#include "../../unit/unit.h"
#include "write.h"

#define YD_DIRECT_COPY_MAX      (1024UL * 1024UL)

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

NTSTATUS
YdWriteSettleAck(
    _Inout_ YD_UNIT *Unit,
    _In_ const YUMEDISK_WRITE_ACK_RANGE *Ack,
    _Inout_ PLIST_ENTRY DoneJobs)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    YD_WRITE_JOB *job = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;
    ULONG end;
    BOOLEAN direct = FALSE;
    BOOLEAN leftPending;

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

        if (candidate->EventId == Ack->EventId) {
            job = candidate;
            break;
        }
    }

    if (job == NULL) {
        /* close 只来自已受理的作业，是否已交付不影响迟到 ACK 的判定。 */
        status = (Ack->EventId <= Unit->WriteEventHighWater)
            ? (NTSTATUS)YUMEDISK_STATUS_EVENT_GONE : STATUS_NOT_FOUND;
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

    if (NT_SUCCESS(Ack->IoStatus) &&
        ((Ack->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) != 0)) {
        if ((Ack->SourceVa == 0) ||
            (Ack->MediaVa == 0) ||
            (Ack->DataLength == 0) ||
            (Ack->DataLength > YD_DIRECT_COPY_MAX)) {
            KeReleaseSpinLock(&Unit->Lock, oldIrql);
            return STATUS_INVALID_PARAMETER;
        }
        direct = TRUE;
    }

    for (index = Ack->SeqBase; index < end; index++) {
        YdBitSet(job->AckBitmap, index);
    }

    job->SettledCount += Ack->SeqCount;
    if (!NT_SUCCESS(Ack->IoStatus) && NT_SUCCESS(job->FinalStatus)) {
        job->FinalStatus = Ack->IoStatus;
    }

    /* 已失败的事件仍消费已发分片，但不再向介质发起新的直接拷贝。 */
    if (!direct || !NT_SUCCESS(job->FinalStatus)) {
        YdWriteMaybeCompleteLocked(Unit, job, DoneJobs);
        leftPending = !job->Queued;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        if (leftPending) {
            YdUnitSignalProgress(Unit);
        }
        return STATUS_SUCCESS;
    }

    /* KMDF 持有本次提交的消息副本；DirectCopiesPending 保活作业。 */
    job->DirectCopiesPending++;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
    __try {
        RtlCopyMemory((PVOID)(ULONG_PTR)Ack->MediaVa,
                      (PVOID)(ULONG_PTR)Ack->SourceVa,
                      Ack->DataLength);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_INVALID_USER_BUFFER;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (!NT_SUCCESS(status) && NT_SUCCESS(job->FinalStatus)) {
        /* 锁外拷贝失败：位图已经记入，但数据没有进介质。整笔写改判失败。 */
        job->FinalStatus = status;
    }

    NT_ASSERT(job->DirectCopiesPending > 0);
    job->DirectCopiesPending--;
    YdWriteMaybeCompleteLocked(Unit, job, DoneJobs);

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdUnitSignalProgress(Unit);

    return status;
}
