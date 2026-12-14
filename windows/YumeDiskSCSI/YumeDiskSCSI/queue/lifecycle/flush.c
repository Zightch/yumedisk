/*++
    queue/lifecycle/flush.c - flush / 安全弹出 worker（PASSIVE、串行）。

    等待与推进方：
      - SYNCHRONIZE CACHE 排空：推进方是写结算、排水片段与页 worker 完成，
        预算 30 秒；
      - 安全弹出排水：同一谓词，预算 5 秒；
      - 安全弹出接管：推进方是回 StopResponse 的应用，预算 3 秒。

    作业队列与单元状态共用 Unit->Lock：置 Removing 之后不会再有新作业入队。
--*/

#include "../../core/defs.h"

static VOID YdFlushThreadRoutine(_In_ PVOID Context);

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

NTSTATUS
YdFlushStart(
    _Inout_ YD_ADAPTER *Adapter)
{
    HANDLE handle = NULL;
    NTSTATUS status;
    PVOID thread = NULL;

    Adapter->FlushStop = 0;
    KeInitializeEvent(&Adapter->FlushWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Adapter->FlushExit, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->FlushProgress, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->AbortEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->WorkerIdle, NotificationEvent, TRUE);
    KeInitializeEvent(&Adapter->WorkerExited, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdFlushThreadRoutine,
                                  Adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = ObReferenceObjectByHandle(handle,
                                       THREAD_ALL_ACCESS,
                                       *PsThreadType,
                                       KernelMode,
                                       &thread,
                                       NULL);
    if (!NT_SUCCESS(status)) {
        /* 引用失败也必须让刚创建的线程退出，否则它会引用已释放的 adapter。 */
        InterlockedExchange(&Adapter->FlushStop, 1);
        KeSetEvent(&Adapter->AbortEvent, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushExit, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(&Adapter->WorkerExited,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
        ZwClose(handle);
        return status;
    }

    ZwClose(handle);

    Adapter->FlushThread = (PETHREAD)thread;
    return STATUS_SUCCESS;
}

static
VOID
YdFlushDrainQueue(
    _Inout_ YD_ADAPTER *Adapter)
{
    YD_UNIT *unit = &Adapter->Unit;

    for (;;) {
        YD_FLUSH_JOB *job = NULL;
        KIRQL oldIrql;
        KIRQL jobIrql;

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        if (!IsListEmpty(&unit->FlushList)) {
            PLIST_ENTRY entry = RemoveHeadList(&unit->FlushList);
            job = CONTAINING_RECORD(entry, YD_FLUSH_JOB, Link);
        }
        KeReleaseSpinLock(&unit->Lock, oldIrql);

        if (job == NULL) {
            break;
        }

        if (job->Kind == YdFlushKindEject) {
            KeAcquireSpinLock(&unit->Lock, &jobIrql);
            unit->EjectActive = FALSE;
            unit->StopAckWaiting = FALSE;
            KeReleaseSpinLock(&unit->Lock, jobIrql);
        }

        if (job->Srb != NULL) {
            YdSrbComplete(Adapter, job->Srb, STATUS_CANCELLED);
        }
        YdFree(job);

        KeAcquireSpinLock(&unit->Lock, &jobIrql);
        if (unit->FlushJobs > 0) {
            unit->FlushJobs--;
        }
        KeReleaseSpinLock(&unit->Lock, jobIrql);
        YdUnitSignalProgress(unit);
    }
}

VOID
YdFlushStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (Adapter->FlushThread != NULL) {
        InterlockedExchange(&Adapter->FlushStop, 1);
        KeSetEvent(&Adapter->AbortEvent, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushExit, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);

        KeWaitForSingleObject(Adapter->FlushThread,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
        ObDereferenceObject(Adapter->FlushThread);
        Adapter->FlushThread = NULL;
    }

    /* 线程退出时已经排空；这里兜底处理极端交错下残留的作业。 */
    YdFlushDrainQueue(Adapter);
}

/* ------------------------------------------------------------------ */
/* 提交                                                                */
/* ------------------------------------------------------------------ */

VOID
YdFlushEnqueueLocked(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    KeClearEvent(&Unit->Adapter->WorkerIdle);
    Unit->FlushJobs++;
    InsertTailList(&Unit->FlushList, &Job->Link);
}

NTSTATUS
YdFlushSubmit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    YD_FLUSH_JOB *job;
    KIRQL oldIrql;

    job = (YD_FLUSH_JOB *)YdAlloc(sizeof(YD_FLUSH_JOB), YD_TAG_JOB);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdFlushKindFlush;
    job->Srb = Srb;
    job->Watermark = (ULONG64)InterlockedCompareExchange64(
        (volatile LONG64 *)&Unit->Adapter->NextEventId, 0, 0);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (Unit->State != YdUnitReady) {
        /* Preparing 还没有媒体可刷：按 BUSY 拒绝，让系统稍后重试。 */
        NTSTATUS reject = (Unit->State == YdUnitPreparing)
            ? STATUS_DEVICE_BUSY
            : STATUS_DEVICE_NOT_CONNECTED;

        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        YdFree(job);
        return reject;
    }

    YdFlushEnqueueLocked(Unit, job);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    KeSetEvent(&Unit->Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
    return STATUS_PENDING;
}

/* ------------------------------------------------------------------ */
/* 谓词                                                                */
/* ------------------------------------------------------------------ */

BOOLEAN
YdDataFlushDrainedLocked(
    _In_ YD_UNIT *Unit,
    _In_ ULONG64 Watermark,
    _In_ BOOLEAN WaitCloses)
{
    PLIST_ENTRY entry;

    /*
     * Slot writes are tracked per EventId: a job stays on PendingWriteList
     * until every fragment is copied, every ack is settled and no DIRECT copy
     * is in flight, so the list is the authoritative "settled" set. Page
     * writes have no EventId; PageWrites covers "queued but not started" plus
     * "copying" and blocks every flush while nonzero. Page reads do not.
     *
     * 写事件终态由驱动权威给出，宿主拿到 closed 才提交或回滚 staging。只有
     * 安全弹出需要等它：介质在接管之后就不再归驱动管，失败事件的 staging
     * 必须先收口。`SYNCHRONIZE CACHE` 不参与——flush 的语义是"已接收的写都
     * 已结算"，staging 的提交/回滚不影响它；让每次 fsync 都等一次宿主投批会
     * 把 flush 拖到空闲投批间隔的量级。
     *
     * 弹出等待的推进方是宿主的持续投批或空闲零槽 flush，等待方是本单元；
     * 两者都在这里由 FlushProgress 唤醒，不另设定时器。
     */
    if (Unit->PageWrites != 0) {
        return FALSE;
    }

    if (WaitCloses && !IsListEmpty(&Unit->WriteCloseList)) {
        return FALSE;
    }

    for (entry = Unit->PendingWriteList.Flink;
         entry != &Unit->PendingWriteList;
         entry = entry->Flink) {

        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        if (job->Queued && (job->EventId <= Watermark)) {
            return FALSE;
        }
    }

    return TRUE;
}

BOOLEAN
YdDataFlushDrained(
    _In_ YD_UNIT *Unit,
    _In_ ULONG64 Watermark,
    _In_ BOOLEAN WaitCloses)
{
    KIRQL oldIrql;
    BOOLEAN drained;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    drained = YdDataFlushDrainedLocked(Unit, Watermark, WaitCloses);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return drained;
}

/* RemoveUnit: 本单元不再产生新作业后，等已有的 flush/eject 作业执行完。 */
VOID
YdFlushWaitIdle(
    _Inout_ YD_UNIT *Unit)
{
    YD_ADAPTER *adapter = Unit->Adapter;

    for (;;) {
        KIRQL oldIrql;
        ULONG jobs;

        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        jobs = Unit->FlushJobs;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);

        if (jobs == 0) {
            return;
        }

        KeClearEvent(&adapter->FlushProgress);
        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        jobs = Unit->FlushJobs;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        if (jobs == 0) {
            return;
        }

        KeWaitForSingleObject(&adapter->FlushProgress,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}

/* 等排水谓词成立；预算耗尽、Abort 或 FlushStop 返回 FALSE。 */
static
BOOLEAN
YdWaitDrained(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG64 Watermark,
    _In_ ULONG BudgetMs,
    _In_ BOOLEAN WaitCloses)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    ULONG64 deadline = KeQueryInterruptTime() + ((ULONG64)BudgetMs * 10000ULL);
    KEVENT *objects[3];

    objects[0] = &adapter->FlushProgress;
    objects[1] = &adapter->AbortEvent;
    objects[2] = &adapter->FlushExit;

    for (;;) {
        LARGE_INTEGER timeout;
        ULONG64 remaining;

        KeClearEvent(&adapter->FlushProgress);

        if ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit)) {
            return FALSE;
        }
        if (YdDataFlushDrained(Unit, Watermark, WaitCloses)) {
            return TRUE;
        }

        remaining = deadline - KeQueryInterruptTime();
        if ((LONG64)remaining <= 0) {
            return FALSE;
        }

        timeout.QuadPart = -(LONGLONG)remaining;
        (VOID)KeWaitForMultipleObjects(3,
                                       (PVOID *)objects,
                                       WaitAny,
                                       Executive,
                                       KernelMode,
                                       FALSE,
                                       &timeout,
                                       NULL);
    }
}

/* ------------------------------------------------------------------ */
/* 作业执行                                                            */
/* ------------------------------------------------------------------ */

static
VOID
YdExecuteFlush(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    YD_ADAPTER *adapter = Unit->Adapter;

    if ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit)) {
        if (Job->Srb != NULL) {
            YdSrbComplete(adapter, Job->Srb, STATUS_CANCELLED);
        }
        return;
    }

    if (!YdWaitDrained(Unit, Job->Watermark, YD_FLUSH_BUDGET_MS, FALSE)) {
        NTSTATUS status = ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit))
            ? STATUS_CANCELLED
            : STATUS_IO_TIMEOUT;
        if (Job->Srb != NULL) {
            YdSrbComplete(adapter, Job->Srb, status);
        }
        return;
    }

    if (Job->Srb != NULL) {
        YdSrbComplete(adapter, Job->Srb, STATUS_SUCCESS);
    }
}

/* 等应用接管 staging。调用前 StopAckWaiting 已置位、事件已清。 */
static
NTSTATUS
YdWaitEjectAck(
    _Inout_ YD_UNIT *Unit,
    _Out_ NTSTATUS *AckStatus)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KEVENT *objects[3];
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;
    KIRQL oldIrql;

    *AckStatus = STATUS_SUCCESS;

    objects[0] = &Unit->StopAckEvent;
    objects[1] = &adapter->AbortEvent;
    objects[2] = &adapter->FlushExit;

    timeout.QuadPart =
        -((LONGLONG)YD_STOP_RESPONSE_TIMEOUT_MS * 10000);

    waitStatus = KeWaitForMultipleObjects(3,
                                          (PVOID *)objects,
                                          WaitAny,
                                          Executive,
                                          KernelMode,
                                          FALSE,
                                          &timeout,
                                          NULL);

    if ((waitStatus == STATUS_WAIT_0) &&
        (adapter->FlushStop == 0) &&
        !YdUnitAbortRequested(Unit)) {

        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        *AckStatus = Unit->StopAckStatus;
        Unit->StopAckWaiting = FALSE;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return STATUS_SUCCESS;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    Unit->StopAckWaiting = FALSE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return (waitStatus == STATUS_TIMEOUT) ? STATUS_IO_TIMEOUT : STATUS_CANCELLED;
}

static
VOID
YdExecuteEject(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KIRQL oldIrql;
    BOOLEAN ready;
    NTSTATUS waitStatus;
    NTSTATUS ackStatus = STATUS_SUCCESS;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    ready = (Unit->State == YdUnitReady) && Unit->EjectPending;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!ready) {
        YdUnitEjectFinish(Unit, Job->Srb, FALSE, STATUS_CANCELLED);
        return;
    }

    if (!YdWaitDrained(Unit, Job->Watermark, YD_EJECT_DRAIN_MS, TRUE)) {
        NTSTATUS status = ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit))
            ? STATUS_CANCELLED
            : STATUS_IO_TIMEOUT;
        YdEventWithdrawStopRequest(adapter, Job->Attempt);
        YdUnitEjectFinish(Unit, Job->Srb, FALSE, status);
        return;
    }

    /* 排水完成：置等待位并清事件，再投 StopRequest。 */
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    ready = (Unit->State == YdUnitReady);
    if (ready) {
        Unit->StopAckWaiting = TRUE;
        Unit->StopAckStatus = STATUS_PENDING;
        KeClearEvent(&Unit->StopAckEvent);
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!ready) {
        YdEventWithdrawStopRequest(adapter, Job->Attempt);
        YdUnitEjectFinish(Unit, Job->Srb, FALSE, STATUS_CANCELLED);
        return;
    }

    YdEventPostStopRequest(adapter, Job->Attempt);

    waitStatus = YdWaitEjectAck(Unit, &ackStatus);

    if (!NT_SUCCESS(waitStatus)) {
        /* 没等到 ack：撤掉未交付的 StopRequest，设备保留。 */
        YdEventWithdrawStopRequest(adapter, Job->Attempt);
        YdUnitEjectFinish(Unit, Job->Srb, FALSE, waitStatus);
        return;
    }

    if (!NT_SUCCESS(ackStatus)) {
        /* 应用明确报告接管失败：StopRequest 已经交付，无法撤回。 */
        YdUnitEjectFinish(Unit, Job->Srb, FALSE, ackStatus);
        return;
    }

    YdUnitEjectFinish(Unit, Job->Srb, TRUE, STATUS_SUCCESS);
}

static
VOID
YdExecuteJob(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    switch (Job->Kind) {
    case YdFlushKindFlush:
        YdExecuteFlush(Unit, Job);
        break;

    case YdFlushKindEject:
        YdExecuteEject(Unit, Job);
        break;

    default:
        if (Job->Srb != NULL) {
            YdSrbComplete(Unit->Adapter, Job->Srb, STATUS_INVALID_DEVICE_REQUEST);
        }
        break;
    }
}

static
VOID
YdFlushThreadRoutine(
    _In_ PVOID Context)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)Context;
    YD_UNIT *unit = &adapter->Unit;

    for (;;) {
        KeWaitForSingleObject(&adapter->FlushWake,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);

        if (adapter->FlushStop != 0) {
            break;
        }

        for (;;) {
            YD_FLUSH_JOB *job = NULL;
            KIRQL oldIrql;

            KeAcquireSpinLock(&unit->Lock, &oldIrql);

            if ((adapter->FlushStop != 0) || IsListEmpty(&unit->FlushList)) {
                /* 队列空与 idle 位在同一把锁里更新，提交方也在这里清位。 */
                KeSetEvent(&adapter->WorkerIdle, IO_NO_INCREMENT, FALSE);
                KeReleaseSpinLock(&unit->Lock, oldIrql);
                break;
            }

            {
                PLIST_ENTRY entry = RemoveHeadList(&unit->FlushList);
                job = CONTAINING_RECORD(entry, YD_FLUSH_JOB, Link);
            }

            KeReleaseSpinLock(&unit->Lock, oldIrql);

            YdExecuteJob(unit, job);
            YdFree(job);

            {
                KIRQL jobIrql;

                KeAcquireSpinLock(&unit->Lock, &jobIrql);
                if (unit->FlushJobs > 0) {
                    unit->FlushJobs--;
                }
                KeReleaseSpinLock(&unit->Lock, jobIrql);
            }
            YdUnitSignalProgress(unit);
        }

        if (adapter->FlushStop != 0) {
            break;
        }
    }

    YdFlushDrainQueue(adapter);

    {
        KIRQL oldIrql;

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        KeSetEvent(&adapter->WorkerIdle, IO_NO_INCREMENT, FALSE);
        KeReleaseSpinLock(&unit->Lock, oldIrql);
    }

    KeSetEvent(&adapter->WorkerExited, IO_NO_INCREMENT, FALSE);

    PsTerminateSystemThread(STATUS_SUCCESS);
}
