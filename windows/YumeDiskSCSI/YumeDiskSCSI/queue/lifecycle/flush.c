/*++
    queue/lifecycle/flush.c - flush / 安全弹出 worker（PASSIVE、串行）。

    等待与推进方：
      - SYNCHRONIZE CACHE 排空：推进方是写结算、排水片段与页 worker 完成，
        预算 30 秒；
      - 安全弹出排水：等所有写和终态交付，预算 5 秒；
      - 安全弹出接管：推进方是回 StopResponse 的应用，预算 3 秒。

    作业队列与单元状态共用 Unit->Lock：置 Removing 之后不会再有新作业入队。
--*/

#include "../../core/memory.h"
#include "../../scsi/sense.h"
#include "../../unit/unit.h"
#include "../event/event.h"
#include "flush.h"

#define YD_STOP_RESPONSE_TIMEOUT_MS 3000UL
#define YD_EJECT_DRAIN_MS           5000UL
#define YD_FLUSH_BUDGET_MS          30000UL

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
YdFlushReleaseJob(
    _Inout_ YD_UNIT *Unit,
    _In_ YD_FLUSH_JOB *Job)
{
    KIRQL oldIrql;

    YdFree(Job);
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    NT_ASSERT(Unit->FlushJobs != 0);
    if (--Unit->FlushJobs == 0) {
        KeSetEvent(&Unit->Adapter->WorkerIdle, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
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
            KeAcquireSpinLock(&unit->Lock, &oldIrql);
            unit->EjectActive = FALSE;
            unit->StopAckWaiting = FALSE;
            KeReleaseSpinLock(&unit->Lock, oldIrql);
        }

        if (job->Srb != NULL) {
            YdSrbComplete(Adapter, job->Srb, STATUS_CANCELLED);
        }
        YdFlushReleaseJob(unit, job);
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
    if (Unit->FlushJobs++ == 0) {
        KeClearEvent(&Unit->Adapter->WorkerIdle);
    }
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

    if (Unit->State != YdUnitReady || Unit->Adapter->FlushStop != 0) {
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

static BOOLEAN
YdDataFlushDrainedLocked(
    _In_ YD_UNIT *Unit,
    _In_ const YD_FLUSH_JOB *Job)
{
    PLIST_ENTRY entry;

    if (Unit->PageWrites != 0) {
        return FALSE;
    }
    if (Job->Kind == YdFlushKindEject) {
        /* EjectPending 已阻止新写。失败作业可能已经摘链，但最后一次填槽拷贝
           还没结束，Writes 会一直计到终态入队。异步批还要等完成回调返回。
           零槽冲刷由发起它的写 worker 同步处理，受 AppKernel 的代次栅栏约束。 */
        return (Unit->Writes == 0) && IsListEmpty(&Unit->WriteCloseList) &&
               (Unit->WriteCloseDeliveries == 0);
    }

    /* 普通 flush 只等待水位内的作业结算，后续写和终态交付不阻塞它。 */
    for (entry = Unit->PendingWriteList.Flink;
         entry != &Unit->PendingWriteList;
         entry = entry->Flink) {

        YD_WRITE_JOB *job = CONTAINING_RECORD(entry, YD_WRITE_JOB, Link);

        if (job->EventId <= Job->Watermark) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOLEAN
YdDataFlushDrained(
    _In_ YD_UNIT *Unit,
    _In_ const YD_FLUSH_JOB *Job)
{
    KIRQL oldIrql;
    BOOLEAN drained;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    drained = YdDataFlushDrainedLocked(Unit, Job);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return drained;
}

/* Removing bars new jobs. Only the last released job signals idle, including
   jobs cancelled from the queue while the worker is exiting. */
VOID
YdFlushWaitIdle(_Inout_ YD_UNIT *Unit)
{
    KeWaitForSingleObject(&Unit->Adapter->WorkerIdle, Executive, KernelMode, FALSE, NULL);
}

/* 排水预算耗尽与拆除取消是不同的 SRB 结果。 */
static
NTSTATUS
YdWaitDrained(
    _Inout_ YD_UNIT *Unit,
    _In_ const YD_FLUSH_JOB *Job)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    ULONG budgetMs = (Job->Kind == YdFlushKindEject) ? YD_EJECT_DRAIN_MS : YD_FLUSH_BUDGET_MS;
    ULONG64 deadline = KeQueryInterruptTime() + ((ULONG64)budgetMs * 10000ULL);
    KEVENT *objects[3];

    objects[0] = &adapter->FlushProgress;
    objects[1] = &adapter->AbortEvent;
    objects[2] = &adapter->FlushExit;

    for (;;) {
        LARGE_INTEGER timeout;
        ULONG64 remaining;

        KeClearEvent(&adapter->FlushProgress);

        if ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit)) {
            return STATUS_CANCELLED;
        }
        if (YdDataFlushDrained(Unit, Job)) {
            return STATUS_SUCCESS;
        }

        remaining = deadline - KeQueryInterruptTime();
        if ((LONG64)remaining <= 0) {
            return ((adapter->FlushStop != 0) || YdUnitAbortRequested(Unit))
                ? STATUS_CANCELLED : STATUS_IO_TIMEOUT;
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

/* 等应用接管 staging。调用前 StopAckWaiting 已置位、事件已清。 */
static
NTSTATUS
YdWaitEjectAck(
    _Inout_ YD_UNIT *Unit,
    _In_ ULONG Attempt)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KEVENT *objects[3];
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;
    NTSTATUS status;
    KIRQL oldIrql;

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

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    Unit->StopAckWaiting = FALSE;
    if ((waitStatus == STATUS_WAIT_0) && !Unit->AbortRequested &&
        (adapter->FlushStop == 0) && (Unit->StopAckStatus != STATUS_PENDING)) {
        /* 明确的拒绝也是已交付的响应，不应撤回 StopRequest。 */
        status = Unit->StopAckStatus;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return status;
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdEventWithdrawStopRequest(adapter, Attempt);
    /* 接管超时是本次移除未获许可，不是链路超时。后者会让同一个弹出
       IOCTL 重发 START STOP UNIT，给每次重发再开一个接管窗口。 */
    return (waitStatus == STATUS_TIMEOUT) ? STATUS_UNABLE_TO_UNLOAD_MEDIA : STATUS_CANCELLED;
}

static
NTSTATUS
YdExecuteEject(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KIRQL oldIrql;
    BOOLEAN ready;
    NTSTATUS status;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    ready = (Unit->State == YdUnitReady) && Unit->EjectPending;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!ready) {
        return STATUS_CANCELLED;
    }

    status = YdWaitDrained(Unit, Job);
    if (status != STATUS_SUCCESS) {
        YdEventWithdrawStopRequest(adapter, Job->Attempt);
        return status;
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
        return STATUS_CANCELLED;
    }

    YdEventPostStopRequest(adapter, Job->Attempt);
    return YdWaitEjectAck(Unit, Job->Attempt);
}

static
VOID
YdExecuteJob(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_FLUSH_JOB *Job)
{
    NTSTATUS status;

    switch (Job->Kind) {
    case YdFlushKindFlush:
        status = YdWaitDrained(Unit, Job);
        break;

    case YdFlushKindEject:
        status = YdExecuteEject(Unit, Job);
        YdUnitEjectFinish(Unit, Job->Srb, status);
        return;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    if (Job->Srb != NULL) {
        YdSrbComplete(Unit->Adapter, Job->Srb, status);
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
                KeReleaseSpinLock(&unit->Lock, oldIrql);
                break;
            }

            {
                PLIST_ENTRY entry = RemoveHeadList(&unit->FlushList);
                job = CONTAINING_RECORD(entry, YD_FLUSH_JOB, Link);
            }

            KeReleaseSpinLock(&unit->Lock, oldIrql);

            YdExecuteJob(unit, job);
            YdFlushReleaseJob(unit, job);
        }

        if (adapter->FlushStop != 0) {
            break;
        }
    }

    YdFlushDrainQueue(adapter);
    KeSetEvent(&adapter->WorkerExited, IO_NO_INCREMENT, FALSE);

    PsTerminateSystemThread(STATUS_SUCCESS);
}
