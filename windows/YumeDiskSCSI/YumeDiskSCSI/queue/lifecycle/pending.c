/*++
    queue/lifecycle/pending.c - 数据面模块的生命周期与在飞结算。

    关闭 / 恢复只做“停用 -> 结算 -> 摘链 -> 完成在锁外”：本模块不碰状态表
    之外的任何模块，也不等外部；媒体线程的 join 与视图解映射不在这里。
    写请求与写批若还有锁外 payload 拷贝（DrainFragments / InFlight）或
    DIRECT 拷贝（DirectCopiesPending），只转移队列所有权，完成留给最后一个持有者。

    数据面是唯一写 Target->Data.* 的地方（read/read.c、read/batch.c、
    write/*.c 同属本模块）：状态 Running/Closing/Closed 与五个计数都在这里
    复位与判空；清空后只报告 YD_EVT_DATA_TERMINATED，拆不拆由控制器决定。
--*/

#include "../../core/defs.h"

/* 适配器初始化：对象构造后调用一次，此时还没有并发。 */
VOID
YdDataInit(
    _Inout_ YD_TARGET *Target)
{
    YdDataResetLocked(Target);
}

/* 锁内：为一个新代次复位数据面私有状态。由状态表在提交建盘时调用。 */
VOID
YdDataResetLocked(
    _Inout_ YD_TARGET *Target)
{
    InitializeListHead(&Target->Data.PostedReadBatches);
    InitializeListHead(&Target->Data.PendingReadList);
    InitializeListHead(&Target->Data.PostedWriteBatches);
    InitializeListHead(&Target->Data.PendingWriteList);

    Target->Data.Reads = 0;
    Target->Data.UnissuedReads = 0;
    Target->Data.Writes = 0;
    Target->Data.Drains = 0;
    Target->Data.Copies = 0;
    Target->Data.ReadGroupCursor = 0;
    Target->Data.State = YdModuleRunning;
}

/* 自己的活清空了吗？清空且处于 Closing 时进入 Closed 并报告控制器。
   推进方：本模块自己的结算路径（读 ack、写排水、DIRECT 拷贝）与拆除时的清扫。 */
VOID
YdDataMaybeTerminate(
    _Inout_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    BOOLEAN report = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if ((Target->Data.State == YdModuleClosing) &&
        (Target->Data.Reads == 0) &&
        (Target->Data.Writes == 0) &&
        (Target->Data.Drains == 0) &&
        (Target->Data.Copies == 0)) {
        Target->Data.State = YdModuleClosed;
        report = (Target->Lifecycle == YdLifecycleRemoving);
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    /* 本模块的计数变化了：重算聚合信号（等待方醒来重查谓词）。 */
    YdStateSignalProgress(Target);

    if (report) {
        YdControllerNotify(Target->Adapter, Target->Index, YD_EVT_DATA_TERMINATED);
    }
}

/* 取消本模块的全部在飞对象。不改模块状态：reset 也调用它（模块仍是 Running）。 */
VOID
YdDataSweepTarget(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;
    LIST_ENTRY doneReadBatches;
    LIST_ENTRY doneReadJobs;
    LIST_ENTRY doneWriteBatches;
    LIST_ENTRY doneWriteJobs;

    InitializeListHead(&doneReadBatches);
    InitializeListHead(&doneReadJobs);
    InitializeListHead(&doneWriteBatches);
    InitializeListHead(&doneWriteJobs);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    /* 读批：全部 retire。 */
    while (!IsListEmpty(&Target->Data.PostedReadBatches)) {
        PLIST_ENTRY entry = RemoveHeadList(&Target->Data.PostedReadBatches);
        YD_READ_BATCH *batch = CONTAINING_RECORD(entry, YD_READ_BATCH, Link);

        batch->Retired = TRUE;
        batch->ResultIdle = FALSE;
        batch->ResultEventCount = batch->NextSlot;
        batch->ResultPending = 0;
        batch->ResultStatus = Status;
        InsertTailList(&doneReadBatches, &batch->Link);
    }

    /* 读 fragment：全部结算。 */
    while (!IsListEmpty(&Target->Data.PendingReadList)) {
        PLIST_ENTRY entry = RemoveHeadList(&Target->Data.PendingReadList);
        YD_READ_FRAGMENT *fragment = CONTAINING_RECORD(entry, YD_READ_FRAGMENT, Link);
        YD_READ_JOB *job = fragment->Owner;

        fragment->Settled = TRUE;
        if (!fragment->Issued && (Target->Data.UnissuedReads > 0)) {
            Target->Data.UnissuedReads--;
        }
        if (Target->Data.Reads > 0) {
            Target->Data.Reads--;
        }

        if (job->Outstanding > 0) {
            job->Outstanding--;
        }
        if (NT_SUCCESS(job->FirstStatus)) {
            job->FirstStatus = Status;
        }
        /* 还有锁外载荷拷贝在飞时不能完成：拷贝结束点会重新检查并收口。 */
        if ((job->Outstanding == 0) && (job->Copies == 0) && !job->Done) {
            job->Done = TRUE;
            InsertTailList(&doneReadJobs, &job->DoneLink);
        }
    }
    Target->Data.UnissuedReads = 0;

    YdWriteSweepLocked(Target, Status, &doneWriteBatches, &doneWriteJobs);

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdReadCompleteRetired(&doneReadBatches);
    YdReadCompleteJobs(&doneReadJobs);
    YdWriteCompleteBatches(&doneWriteBatches);
    YdWriteCompleteJobs(&doneWriteJobs);

    YdStateSignalProgress(Target);
    YdDataMaybeTerminate(Target);
}

/* 关数据面：自己的 SRB / 槽 / 批自己取消，强制完成，不等外部。 */
VOID
YdDataClose(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if (Target->Data.State == YdModuleRunning) {
        Target->Data.State = YdModuleClosing;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    YdDataSweepTarget(Target, Status);
}

VOID
YdDataSweepAll(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ NTSTATUS Status)
{
    ULONG index;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YdDataSweepTarget(&Adapter->Targets[index], Status);
    }
}

/* 锁外拷贝是否落地（flush / reset 的屏障谓词）。 */
BOOLEAN
YdDataIdle(
    _In_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    BOOLEAN idle;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    idle = (Target->Data.Drains == 0) && (Target->Data.Copies == 0);
    KeReleaseSpinLock(&Target->Lock, oldIrql);
    return idle;
}

/* flush 水位谓词：水位之前的写请求都还在本模块，由本模块自己回答。 */
BOOLEAN
YdDataFlushDrained(
    _In_ YD_TARGET *Target,
    _In_ ULONG64 Watermark)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    BOOLEAN drained = TRUE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    for (entry = Target->Data.PendingWriteList.Flink;
         entry != &Target->Data.PendingWriteList;
         entry = entry->Flink) {

        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        if (job->EventId <= Watermark) {
            drained = FALSE;
            break;
        }
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);
    return drained;
}
