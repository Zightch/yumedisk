/*++
    queue/read/read.c - 读请求受理、分片、填槽。

    一个 READ SRB 按 ReadSplitBytes 拆成 fragment，每个 fragment 一个 EventId。
    fragment 先挂在 Target->Data.PendingReadList（Issued=FALSE），由 YdReadFillLocked
    填进 posted 读批的槽；槽写进应用缓冲的 32 字节事件记录。载荷由应用在 ack
    里给出，结算在 queue/read/batch.c。
--*/

#include "../../core/defs.h"

static
YD_READ_FRAGMENT *
YdTakeUnissuedLocked(
    _Inout_ YD_TARGET *Target)
{
    PLIST_ENTRY entry;

    for (entry = Target->Data.PendingReadList.Flink;
         entry != &Target->Data.PendingReadList;
         entry = entry->Flink) {

        YD_READ_FRAGMENT *fragment = CONTAINING_RECORD(entry, YD_READ_FRAGMENT, Link);

        if (!fragment->Issued && !fragment->Settled) {
            fragment->Issued = TRUE;
            if (Target->Data.UnissuedReads > 0) {
                Target->Data.UnissuedReads--;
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

    /* 一个 32 字节结构体写，不是载荷拷贝；必须在锁内，才能让 EventCount
       与事件内容对 flush / cancel 的 retire 保持原子。 */
    event = (PYUMEDISK_READ_SLOT_EVENT)(ULONG_PTR)
        (Batch->ResultVa + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
         ((ULONG64)Slot * sizeof(YUMEDISK_READ_SLOT_EVENT)));

    event->EventId = Fragment->EventId;
    event->TargetId = Batch->Target->Index;
    event->Reserved0 = 0;
    event->Lba = Fragment->Lba;
    event->BlockCount = Fragment->BlockCount;
    event->DataLength = Fragment->DataLength;
}

/* 按组轮转：取 GroupId 大于游标的最小批；没有更大的就回绕到最小的组。
   每轮每个组只填一格，保证多个读 worker 的批都被推进，而不是一个批先吃光
   全部读、其它 worker 一直等一个没有事件的批。调用方持有 TargetLock。 */
static
YD_READ_BATCH *
YdNextReadBatchLocked(
    _Inout_ YD_TARGET *Target)
{
    PLIST_ENTRY head = &Target->Data.PostedReadBatches;
    PLIST_ENTRY entry;
    YD_READ_BATCH *after = NULL;
    YD_READ_BATCH *first = NULL;
    ULONG cursor = Target->Data.ReadGroupCursor;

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
    _Inout_ YD_TARGET *Target,
    _Inout_ PLIST_ENTRY Completed)
{
    for (;;) {
        YD_READ_BATCH *batch;
        YD_READ_FRAGMENT *fragment;

        if (Target->Data.UnissuedReads == 0) {
            break;
        }

        batch = YdNextReadBatchLocked(Target);
        if (batch == NULL) {
            break;
        }

        fragment = YdTakeUnissuedLocked(Target);
        if (fragment == NULL) {
            break;
        }

        YdWriteReadEventLocked(batch, batch->NextSlot, fragment);
        batch->NextSlot++;
        Target->Data.ReadGroupCursor = batch->GroupId;

        if (batch->NextSlot == batch->SlotCount) {
            RemoveEntryList(&batch->Link);
            batch->Retired = TRUE;
            batch->ResultIdle = FALSE;
            batch->ResultEventCount = batch->NextSlot;
            /* 填满时仍有读在等槽：交给应用做批槽回升（IDLE 分支才写 0）。 */
            batch->ResultPending = Target->Data.UnissuedReads;
            batch->ResultStatus = STATUS_SUCCESS;
            InsertTailList(Completed, &batch->Link);
        }
    }

    return (Target->Data.UnissuedReads > 0);
}

VOID
YdReadCompleteJobs(
    _Inout_ PLIST_ENTRY Completed)
{
    while (!IsListEmpty(Completed)) {
        PLIST_ENTRY entry = RemoveHeadList(Completed);
        YD_READ_JOB *job = CONTAINING_RECORD(entry, YD_READ_JOB, DoneLink);

        YdSrbComplete(job->Target->Adapter, job->Srb, job->FirstStatus);
        YdFree(job);
    }
}

/* 失败一笔读：未发槽的兄弟一并失败；已发槽的兄弟等各自的 ack。
   未发槽的兄弟按正常结算摘链，并归还它仍占着的 UnissuedReads，否则残留节点
   会被拆除 sweep 再结算一次、把 job 释放后的地址留在链表里。
   调用方必须持有 TargetLock。返回需要锁外完成的 job（可能为空）。 */
VOID
YdReadFailJob(
    _Inout_ YD_TARGET *Target,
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
        if (Target->Data.UnissuedReads > 0) {
            Target->Data.UnissuedReads--;
        }
        if (Target->Data.Reads > 0) {
            Target->Data.Reads--;
        }
        Job->Outstanding--;
    }
}

BOOLEAN
YdReadQueue(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Lba)
{
    ULONG length = Srb->DataTransferLength;
    ULONG sectorSize = 0;
    ULONG splitBytes = 0;
    ULONG fragmentCount;
    ULONG index;
    YD_READ_JOB *job;
    SIZE_T allocation;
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

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    sectorSize = Target->SectorSize;
    splitBytes = Target->ReadSplitBytes;
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (sectorSize == 0) {
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    /* 分片数按 ReadSplitBytes；0 表示不拆。length 已在上面排除 0，
       用 1 + (length - 1) / splitBytes 避免 length + splitBytes - 1 回绕。 */
    if (splitBytes != 0) {
        fragmentCount = 1 + (length - 1) / splitBytes;
    } else {
        fragmentCount = 1;
    }

    if (fragmentCount == 0) {
        YdSrbSetStatus(Srb, STATUS_INVALID_PARAMETER);
        return FALSE;
    }

    allocation = sizeof(YD_READ_JOB) +
                 ((SIZE_T)(fragmentCount - 1) * sizeof(YD_READ_FRAGMENT));

    job = (YD_READ_JOB *)YdAlloc(allocation, YD_TAG_READ);
    if (job == NULL) {
        YdSrbSetStatus(Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    job->Target = Target;
    job->Srb = Srb;
    job->FragmentCount = fragmentCount;
    job->Outstanding = fragmentCount;
    job->Copies = 0;
    job->FirstStatus = STATUS_SUCCESS;
    job->Done = FALSE;
    InitializeListHead(&job->DoneLink);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if ((Target->Lifecycle == YdLifecycleReady) &&
        Target->Configured &&
        (Target->SectorSize == sectorSize)) {

        admitted = TRUE;
        SrbSetSrbStatus(Srb, SRB_STATUS_PENDING);

        for (index = 0; index < fragmentCount; index++) {
            YD_READ_FRAGMENT *fragment = &job->Fragments[index];
            ULONG offset = index * (splitBytes != 0 ? splitBytes : length);
            ULONG fragmentLength = (splitBytes != 0) ? splitBytes : length;

            if (fragmentLength > length - offset) {
                fragmentLength = length - offset;
            }

            fragment->Owner = job;
            fragment->EventId =
                (ULONG64)InterlockedIncrement64((volatile LONG64 *)&Target->Adapter->NextEventId);
            if (fragment->EventId > Target->ReadEventHighWater) {
                Target->ReadEventHighWater = fragment->EventId;
            }
            fragment->ByteOffset = offset;
            fragment->DataLength = fragmentLength;
            fragment->Lba = Lba + (offset / sectorSize);
            fragment->BlockCount = fragmentLength / sectorSize;
            fragment->Issued = FALSE;
            fragment->Settled = FALSE;

            InsertTailList(&Target->Data.PendingReadList, &fragment->Link);
        }

        Target->Data.Reads += fragmentCount;
        Target->Data.UnissuedReads += fragmentCount;

        (VOID)YdReadFillLocked(Target, &completedBatches);
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (!admitted) {
        YdFree(job);
        YdSrbSetStatus(Srb, STATUS_DEVICE_NOT_READY);
        return FALSE;
    }

    YdReadCompleteRetired(&completedBatches);
    YdReadCompleteJobs(&completedJobs);

    return TRUE;
}
