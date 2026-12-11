/*++
    queue/lifecycle/flush.c - flush / 弹出 / reset 屏障 worker（PASSIVE、串行）。

    等待与推进方：
      - flush 排空：推进方是写结算路径和媒体 worker 的完成路径（signal FlushProgress），
        预算 30 秒（契约 §7.6）；
      - 弹出排空：同一谓词，预算 5 秒；
      - 弹出接管：推进方是回 AdoptStagingAck 的应用，预算 3 秒；
      - reset 屏障：没有预算，推进方是驱动自己的 DIRECT 拷贝结束点。
--*/

#include "../../core/defs.h"

static VOID YdFlushThreadRoutine(_In_ PVOID Context);

static
VOID
YdEjectSettleOwner(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job,
    _In_ NTSTATUS Status);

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

    InitializeListHead(&Adapter->FlushList);
    Adapter->FlushStop = 0;
    KeInitializeEvent(&Adapter->FlushWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Adapter->FlushExit, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->FlushProgress, NotificationEvent, FALSE);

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
    ZwClose(handle);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    Adapter->FlushThread = (PETHREAD)thread;
    return STATUS_SUCCESS;
}

VOID
YdFlushStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (Adapter->FlushThread == NULL) {
        YD_TRACE_ON("FLSTOP:no-thread");
        return;
    }

    InterlockedExchange(&Adapter->FlushStop, 1);
    KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Adapter->FlushExit, IO_NO_INCREMENT, FALSE);

    YD_TRACE_ON("FLSTOP:wait");
    KeWaitForSingleObject(Adapter->FlushThread, Executive, KernelMode, FALSE, NULL);
    YD_TRACE_ON("FLSTOP:joined");
    ObDereferenceObject(Adapter->FlushThread);
    Adapter->FlushThread = NULL;

    /* 排着的 flush / 弹出 / 屏障作业：完成它们的 SRB，不留 pending。 */
    for (;;) {
        YD_FLUSH_JOB *job = NULL;
        KIRQL oldIrql;

        KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
        if (!IsListEmpty(&Adapter->FlushList)) {
            PLIST_ENTRY entry = RemoveHeadList(&Adapter->FlushList);
            job = CONTAINING_RECORD(entry, YD_FLUSH_JOB, Link);
        }
        KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

        if (job == NULL) {
            break;
        }

        if (job->Srb != NULL) {
            YdSrbComplete(Adapter, job->Srb, STATUS_CANCELLED);
        }
        /* 还没轮到的弹出作业：结算它的生命周期作业，控制器按取消完成。 */
        if (job->Kind == YdFlushKindEject) {
            YdEjectSettleOwner(Adapter, job, STATUS_CANCELLED);
        }
        YdFlushJobFree(Adapter, job);
    }

    YD_TRACE_ON("FLSTOP:exit");
}

YD_FLUSH_JOB *
YdFlushJobAllocate(
    _Inout_ YD_ADAPTER *Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
    return (YD_FLUSH_JOB *)YdAlloc(sizeof(YD_FLUSH_JOB), YD_TAG_JOB);
}

VOID
YdFlushJobFree(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job)
{
    UNREFERENCED_PARAMETER(Adapter);
    YdFree(Job);
}

NTSTATUS
YdFlushSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_FLUSH_JOB *Job)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    InsertTailList(&Adapter->FlushList, &Job->Link);
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

VOID
YdFlushSignalProgress(
    _Inout_ YD_ADAPTER *Adapter)
{
    KeSetEvent(&Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* 谓词                                                                */
/* ------------------------------------------------------------------ */

/* 谓词：每个 target 的 flush 水位由数据面与媒体面各自回答，不让本模块
   直接读别的模块的队列。 */

static
BOOLEAN
YdFlushSetDrained(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ const ULONG *Set,
    _In_ const ULONG64 *Watermarks)
{
    ULONG index;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YD_TARGET *target;

        if ((Set[index / 32] & (1UL << (index % 32))) == 0) {
            continue;
        }

        target = &Adapter->Targets[index];

        if (!YdDataFlushDrained(target, Watermarks[index]) ||
            !YdMediaFlushDrained(target, Watermarks[index])) {
            return FALSE;
        }
    }

    return TRUE;
}

/* 锁外拷贝屏障谓词：数据面 Drains/Copies 与媒体面 Pending 都归零。
   reset 复用这一份（不再各写一套）。 */
BOOLEAN
YdFlushCopiesDrained(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ const ULONG *Set)
{
    ULONG index;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YD_TARGET *target;

        if ((Set[index / 32] & (1UL << (index % 32))) == 0) {
            continue;
        }

        target = &Adapter->Targets[index];

        if (!YdDataIdle(target) || !YdMediaIdle(target)) {
            return FALSE;
        }
    }

    return TRUE;
}

/* 等待一个谓词成立，带预算；推进方由调用方在注释里写明。 */
static
BOOLEAN
YdWaitWithBudget(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ const ULONG *Set,
    _In_ const ULONG64 *Watermarks,
    _In_ ULONG BudgetMs,
    _In_ BOOLEAN CopiesBarrier)
{
    ULONG64 deadline = KeQueryInterruptTime() + ((ULONG64)BudgetMs * 10000ULL);
    KEVENT *objects[2];

    objects[0] = &Adapter->FlushProgress;
    objects[1] = &Adapter->FlushExit;

    for (;;) {
        ULONG64 remaining;
        LARGE_INTEGER timeout;
        NTSTATUS waitStatus;

        timeout.QuadPart = 0;
        KeClearEvent(&Adapter->FlushProgress);

        if (CopiesBarrier) {
            if (YdFlushCopiesDrained(Adapter, Set)) {
                return TRUE;
            }
        } else {
            if (YdFlushSetDrained(Adapter, Set, Watermarks)) {
                return TRUE;
            }
        }

        if (CopiesBarrier) {
            /* 无预算：推进方是驱动自己的拷贝结束点。 */
            waitStatus = KeWaitForMultipleObjects(2,
                                                  (PVOID *)objects,
                                                  WaitAny,
                                                  Executive,
                                                  KernelMode,
                                                  FALSE,
                                                  NULL,
                                                  NULL);
        } else {
            remaining = deadline - KeQueryInterruptTime();
            if ((LONG64)remaining <= 0) {
                return FALSE;
            }
            timeout.QuadPart = -(LONGLONG)remaining;
            waitStatus = KeWaitForMultipleObjects(2,
                                                  (PVOID *)objects,
                                                  WaitAny,
                                                  Executive,
                                                  KernelMode,
                                                  FALSE,
                                                  &timeout,
                                                  NULL);
            if (waitStatus == STATUS_TIMEOUT) {
                continue;   /* 回到谓词检查，remaining <= 0 时返回 FALSE */
            }
        }

        if (Adapter->FlushStop != 0) {
            return FALSE;
        }
    }
}

/* ------------------------------------------------------------------ */
/* 作业执行                                                             */
/* ------------------------------------------------------------------ */

static
VOID
YdExecuteFlush(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job)
{
    ULONG64 watermarks[YD_MAX_TARGETS];
    ULONG set[8];
    ULONG index;
    ULONG64 watermark;

    RtlCopyMemory(set, Job->Targets, sizeof(set));

    watermark = (ULONG64)InterlockedCompareExchange64(
        (volatile LONG64 *)&Adapter->NextEventId, 0, 0);
    for (index = 0; index < YD_MAX_TARGETS; index++) {
        watermarks[index] = watermark;
    }

    if (!YdWaitWithBudget(Adapter, set, watermarks, YD_FLUSH_BUDGET_MS, FALSE)) {
        if (Job->Srb != NULL) {
            YdSrbComplete(Adapter, Job->Srb, STATUS_IO_TIMEOUT);
        }
        return;
    }

    if (Job->Srb != NULL) {
        YdSrbComplete(Adapter, Job->Srb, STATUS_SUCCESS);
    }
}

/* 弹出第二段完成后结算生命周期作业：置结果与 EjectDone，唤醒控制器。
   作业本身（与它的 SRB）仍由控制器完成。 */
static
VOID
YdEjectSettleOwner(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job,
    _In_ NTSTATUS Status)
{
    if (Job->Owner == NULL) {
        return;
    }

    Job->Owner->Result = Status;
    InterlockedExchange(&Job->Owner->EjectDone, 1);
    YdControllerKickQueue(Adapter);
}

static
VOID
YdExecuteEject(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job)
{
    YD_TARGET *target = &Adapter->Targets[Job->TargetId];
    ULONG set[8];
    ULONG64 watermarks[YD_MAX_TARGETS];
    ULONG index;
    KEVENT *objects[2];
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;
    NTSTATUS answer;

    /* 第一段（控制器）已经置好 EjectPending / attempt / 水位。 */
    if (!YdStateIsPresent(target)) {
        YdEjectSettleOwner(Adapter, Job, STATUS_DEVICE_NOT_CONNECTED);
        return;
    }

    RtlZeroMemory(set, sizeof(set));
    set[Job->TargetId / 32] |= (1UL << (Job->TargetId % 32));
    for (index = 0; index < YD_MAX_TARGETS; index++) {
        watermarks[index] = Job->EjectWatermark;
    }

    if (!YdWaitWithBudget(Adapter, set, watermarks, YD_EJECT_DRAIN_MS, FALSE)) {
        YdStateFinishEject(target, FALSE);
        YdEjectSettleOwner(Adapter, Job, STATUS_IO_TIMEOUT);
        return;
    }

    KeClearEvent(&target->EjectAckEvent);
    if (!YdStateBeginEjectAnswerWait(target, Job->Attempt)) {
        YdStateFinishEject(target, FALSE);
        YdEjectSettleOwner(Adapter, Job, STATUS_DEVICE_NOT_CONNECTED);
        return;
    }

    /* 排空完成：把 StopPending 投进会话事件通道（会话已关时通道会丢弃它），
       再等应用 ack。 */
    YdEventPostStopPending(Adapter, Job->TargetId, Job->Attempt);

    objects[0] = &target->EjectAckEvent;
    objects[1] = &Adapter->FlushExit;
    timeout.QuadPart = -((LONGLONG)YD_ADOPT_ACK_MS * 10000);

    waitStatus = KeWaitForMultipleObjects(2,
                                          (PVOID *)objects,
                                          WaitAny,
                                          Executive,
                                          KernelMode,
                                          FALSE,
                                          &timeout,
                                          NULL);

    if ((waitStatus != STATUS_WAIT_0) || (Adapter->FlushStop != 0)) {
        /* 应用没有在 3 秒内回 ack：弹出失败，设备保留。还没写进提交的
           StopPending 撤掉；已经交付的那条收不回来，由 attempt 号让迟到的
           ack 被拒绝。 */
        YdEventWithdrawStopPending(Adapter, Job->TargetId, Job->Attempt);
        YdStateFinishEject(target, FALSE);
        YdEjectSettleOwner(Adapter, Job, STATUS_IO_TIMEOUT);
        return;
    }

    answer = YdStateEjectAnswerStatus(target);

    if (NT_SUCCESS(answer)) {
        YdStateFinishEject(target, TRUE);
        YdEjectSettleOwner(Adapter, Job, STATUS_SUCCESS);
    } else {
        YdStateFinishEject(target, FALSE);
        YdEjectSettleOwner(Adapter, Job, answer);
    }
}

static
VOID
YdExecuteResetBarrier(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job)
{
    ULONG index;

    (VOID)YdWaitWithBudget(Adapter, Job->Targets, NULL, 0, TRUE);

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        if ((Job->Targets[index / 32] & (1UL << (index % 32))) != 0) {
            YdStateEndReset(&Adapter->Targets[index]);
        }
    }

    if (Job->Srb != NULL) {
        YdSrbComplete(Adapter, Job->Srb, STATUS_SUCCESS);
    }
}

static
VOID
YdExecuteFlushJob(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_FLUSH_JOB *Job)
{
    switch (Job->Kind) {
    case YdFlushKindFlush:
        YdExecuteFlush(Adapter, Job);
        break;
    case YdFlushKindEject:
        YdExecuteEject(Adapter, Job);
        break;
    case YdFlushKindResetBarrier:
        YdExecuteResetBarrier(Adapter, Job);
        break;
    default:
        if (Job->Srb != NULL) {
            YdSrbComplete(Adapter, Job->Srb, STATUS_INVALID_DEVICE_REQUEST);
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

    for (;;) {
        YD_FLUSH_JOB *job = NULL;
        KIRQL oldIrql;

        KeWaitForSingleObject(&adapter->FlushWake, Executive, KernelMode, FALSE, NULL);

        if (adapter->FlushStop != 0) {
            break;
        }

        for (;;) {
            KeAcquireSpinLock(&adapter->AdapterLock, &oldIrql);
            if (!IsListEmpty(&adapter->FlushList)) {
                PLIST_ENTRY entry = RemoveHeadList(&adapter->FlushList);
                job = CONTAINING_RECORD(entry, YD_FLUSH_JOB, Link);
            }
            KeReleaseSpinLock(&adapter->AdapterLock, oldIrql);

            if (job == NULL) {
                break;
            }

            YD_TRACE_ARG2("FLW:job", job->Kind, job->TargetId);
            YdExecuteFlushJob(adapter, job);
            YD_TRACE_ON("FLW:done");
            YdFlushJobFree(adapter, job);
            job = NULL;
        }
    }

    YD_TRACE_ON("FLW:exit");
    PsTerminateSystemThread(STATUS_SUCCESS);
}
