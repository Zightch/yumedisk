/*++
    core/controller.c - 控制器 worker。

    一个 PASSIVE、每 adapter 一个的线程：
      - 每 target 一条 FIFO 作业队列；控制器遍历 target，取队头，
        前置满足才执行，否则留队等下一次调度（同一 target 保序，不同 target
        互不阻塞）；
      - 拆除 = Lifecycle → REMOVING → 给三块模块各发一条关闭命令（不 join） →
        收齐 DATA / EVENT / MEDIA 三个 Terminated 位 → FinishRemove；
      - 拆除 / RemoveAll 的 SRB 暂存在 target 的 RemoveWaiters 里，位齐后由
        控制器完成（RemoveAll 用剩余 target 计数决定何时完成它的 SRB）。

    控制器线程永不阻塞：它只受理动作、只收聚合位，不 join 任何线程、不轮询计数。
--*/

#include "defs.h"

static VOID YdControllerThreadRoutine(_In_ PVOID Context);

static
NTSTATUS
YdControllerCreateThread(
    _Inout_ YD_ADAPTER *Adapter)
{
    HANDLE handle = NULL;
    NTSTATUS status;
    PVOID thread = NULL;

    KeInitializeEvent(&Adapter->ControllerWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Adapter->ControllerExit, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdControllerThreadRoutine,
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

    Adapter->ControllerThread = (PETHREAD)thread;
    return STATUS_SUCCESS;
}

NTSTATUS
YdControllerStart(
    _Inout_ YD_ADAPTER *Adapter)
{
    Adapter->Stop = 0;
    Adapter->SubmitsInFlight = 0;
    KeInitializeEvent(&Adapter->SubmitsIdle, NotificationEvent, TRUE);
    RtlZeroMemory(Adapter->TargetEvents, sizeof(Adapter->TargetEvents));
    RtlZeroMemory(Adapter->TargetTerminated, sizeof(Adapter->TargetTerminated));

    return YdControllerCreateThread(Adapter);
}

/* ------------------------------------------------------------------ */
/* 作业分配 / 提交                                                      */
/* ------------------------------------------------------------------ */

YD_JOB *
YdJobAllocate(
    _Inout_ YD_ADAPTER *Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);

    /* 池分配在锁外；队列本身无界，没有槽计数。 */
    return (YD_JOB *)YdAlloc(sizeof(YD_JOB), YD_TAG_JOB);
}

VOID
YdJobFree(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    UNREFERENCED_PARAMETER(Adapter);

    if (Job->Entries != NULL) {
        YdFree(Job->Entries);
        Job->Entries = NULL;
    }
    YdFree(Job);
}

/* 提交前把队列单元准备好（分配失败时调用方还回作业，不留下任何状态）。
   RemoveAll 一个作业对应 YD_MAX_TARGETS 个单元，共享同一个 YD_JOB。 */
NTSTATUS
YdControllerPrepareJob(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    ULONG count;
    ULONG index;

    UNREFERENCED_PARAMETER(Adapter);

    count = (Job->Kind == YdJobRemoveAll) ? YD_MAX_TARGETS : 1;

    Job->Entries = (YD_JOB_ENTRY *)YdAlloc(sizeof(YD_JOB_ENTRY) * count, YD_TAG_JOB);
    if (Job->Entries == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Job->EntryCount = count;
    Job->Refs = (LONG)count;

    for (index = 0; index < count; index++) {
        Job->Entries[index].Job = Job;
        Job->Entries[index].TargetId =
            (Job->Kind == YdJobRemoveAll) ? index : Job->TargetId;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
YdControllerSubmitJob(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_JOB *Job)
{
    ULONG index;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    /* 先登记提交、再读 Stop：停止方置 Stop 后等这里归零，才不会出现
       "读到未停止、入队时控制器已经排空完" 的孤儿作业。 */
    if (InterlockedIncrement(&Adapter->SubmitsInFlight) == 1) {
        KeClearEvent(&Adapter->SubmitsIdle);
    }

    if (InterlockedCompareExchange(&Adapter->Stop, 0, 0) != 0) {
        /* 控制器已停止：确定失败，不把作业留在没人处理的队列里。 */
        status = STATUS_DELETE_PENDING;
        goto Done;
    }

    if (Job->Kind == YdJobRemoveAll) {
        for (index = 0; index < Job->EntryCount; index++) {
            YD_TARGET *target = &Adapter->Targets[index];

            KeAcquireSpinLock(&target->Lock, &oldIrql);
            InsertTailList(&target->JobQueue, &Job->Entries[index].Link);
            KeReleaseSpinLock(&target->Lock, oldIrql);
        }
    } else {
        YD_TARGET *target;

        if ((Job->TargetId >= YD_MAX_TARGETS) || (Job->EntryCount == 0)) {
            status = STATUS_INVALID_PARAMETER;
            goto Done;
        }

        target = &Adapter->Targets[Job->TargetId];

        KeAcquireSpinLock(&target->Lock, &oldIrql);

        /* 唯一保留 BUSY 的路径：PnP 系统移除，SRB 所有权在端口驱动手里。 */
        if ((Job->Kind == YdJobSystemRemove) &&
            (Job->Srb != NULL) &&
            !IsListEmpty(&target->JobQueue)) {
            KeReleaseSpinLock(&target->Lock, oldIrql);
            status = STATUS_DEVICE_BUSY;
            goto Done;
        }

        InsertTailList(&target->JobQueue, &Job->Entries[0].Link);
        KeReleaseSpinLock(&target->Lock, oldIrql);
    }

    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);

Done:
    if (InterlockedDecrement(&Adapter->SubmitsInFlight) == 0) {
        KeSetEvent(&Adapter->SubmitsIdle, IO_NO_INCREMENT, FALSE);
    }
    return status;
}

VOID
YdControllerKickQueue(
    _Inout_ YD_ADAPTER *Adapter)
{
    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);
}

VOID
YdControllerNotify(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId,
    _In_ ULONG64 Bits)
{
    if (TargetId >= YD_MAX_TARGETS) {
        return;
    }

    InterlockedOr64((volatile LONG64 *)&Adapter->TargetEvents[TargetId], (LONG64)Bits);
    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* 作业完成                                                             */
/* ------------------------------------------------------------------ */

static
VOID
YdJobComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    if (Job->Srb != NULL) {
        if (Job->Ioctl) {
            YdControlCompleteJob(Adapter, Job->Srb, Job->Result);
        } else {
            YdSrbComplete(Adapter, Job->Srb, Job->Result);
        }
        Job->Srb = NULL;
    }

    if (Job->WaitForCompletion) {
        KeSetEvent(&Job->DoneEvent, IO_NO_INCREMENT, FALSE);
    } else {
        YdJobFree(Adapter, Job);
    }
}

/* 一个队列单元完成：Refs 归零时完成整个作业（RemoveAll 的最后一个 target）。 */
static
VOID
YdJobEntryDone(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB_ENTRY *Entry,
    _In_ NTSTATUS Status)
{
    YD_JOB *job = Entry->Job;

    /* 注意 STATUS_DEVICE_BUSY 是 warning（NT_SUCCESS 为真），所以这里不能只
       记录 !NT_SUCCESS 的状态；最后一个完成的单元决定作业结果。 */
    job->Result = Status;

    if (InterlockedDecrement(&job->Refs) == 0) {
        YdJobComplete(Adapter, job);
    }

    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* 拆除编排：控制器只发命令、只收 Terminated 位                          */
/* ------------------------------------------------------------------ */

/* 取走该 target 的事件位，把 Terminated 累积到控制器自己的记录里。
   只由控制器线程调用。 */
static
VOID
YdHarvestTerminated(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    LONG64 bits;

    bits = InterlockedExchange64((volatile LONG64 *)&Adapter->TargetEvents[TargetId], 0);
    Adapter->TargetTerminated[TargetId] |= ((ULONG64)bits & YD_EVT_ALL_TERMINATED);
}

/* 三个模块都报过 Terminated 且仍在拆除 → FinishRemove，并把等这次拆除的
   队列单元摘下、在锁外完成。返回 TRUE 表示已经收口。 */
static
BOOLEAN
YdControllerTryFinish(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    YD_TARGET *target = &Adapter->Targets[TargetId];
    LIST_ENTRY waiters;
    PLIST_ENTRY entry;

    YdHarvestTerminated(Adapter, TargetId);

    if ((Adapter->TargetTerminated[TargetId] & YD_EVT_ALL_TERMINATED) !=
        YD_EVT_ALL_TERMINATED) {
        return FALSE;
    }

    if (!YdStateFinishRemove(target, &waiters)) {
        return FALSE;
    }

    while (!IsListEmpty(&waiters)) {
        entry = RemoveHeadList(&waiters);
        YdJobEntryDone(Adapter, CONTAINING_RECORD(entry, YD_JOB_ENTRY, Link),
                       STATUS_SUCCESS);
    }

    YdAdapterBusChange(Adapter, TargetId);
    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

/* 拆除三段式的前两段：状态表 → REMOVING，然后给三个模块各发一条关闭命令。
   模块自己取消自己的 SRB / 槽 / 拷贝，清空后置自己的 Terminated 位。
   返回三块是否已经同步清空（没有可拆的东西也算清空）。 */
static
BOOLEAN
YdBeginTargetRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Settle)
{
    YD_TARGET *target = &Adapter->Targets[TargetId];

    if (!YdStateBeginRemove(target)) {
        YD_TRACE_ARG("RM:not-present", TargetId);
        return TRUE;
    }

    YD_TRACE_ARG("RM:begin", TargetId);

    /* 本次拆除从零开始：上一代收口时三个位都已取走，不会残留。 */
    Adapter->TargetTerminated[TargetId] = 0;

    YdMediaBeginClose(target, Settle);
    YdDataClose(target, Settle);
    YdEventClose(target, Settle);

    YdHarvestTerminated(Adapter, TargetId);

    return (Adapter->TargetTerminated[TargetId] & YD_EVT_ALL_TERMINATED) ==
           YD_EVT_ALL_TERMINATED;
}

static
VOID
YdAddRemoveWaiter(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_JOB_ENTRY *Entry)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    InsertTailList(&Target->RemoveWaiters, &Entry->Link);
    KeReleaseSpinLock(&Target->Lock, oldIrql);
}

/* ------------------------------------------------------------------ */
/* 作业执行体                                                           */
/* ------------------------------------------------------------------ */

static
NTSTATUS
YdExecuteCreate(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    YD_TARGET *target = &Adapter->Targets[Job->TargetId];
    const YUMEDISK_CREATE_DISK *create = &Job->Create;
    YD_VIEW view;
    NTSTATUS status;

    view.Base = 0;
    view.Size = 0;

    if (create->MediaSection != 0) {
        status = YdMediaMapView(target,
                                (PVOID)(ULONG_PTR)create->MediaSection,
                                create->SectorCount * create->SectorSize,
                                &view);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        status = YdMediaStartWorker(target);
        if (!NT_SUCCESS(status)) {
            YdMediaUnmapView(target, &view);
            return status;
        }
    }

    /* 资源齐备，一次提交。视图在提交成功时转交媒体模块所有。 */
    status = YdStateCommitCreate(target, create, view.Base, view.Size);
    if (!NT_SUCCESS(status)) {
        /* 失败清理只释放自己映射的视图，不碰模块状态。
           控制器已保证 target 为 Empty，正常路径不会走到这里。 */
        if (view.Base != 0) {
            YdMediaUnmapView(target, &view);
        }
        return status;
    }

    YdAdapterBusChange(Adapter, Job->TargetId);
    return STATUS_SUCCESS;
}

/* 返回 TRUE 表示单元已经完成（可以立刻释放）；FALSE 表示挂在 target 上
   等 Terminated 位，由 FinishRemove 完成。 */
static
BOOLEAN
YdExecuteRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB_ENTRY *Entry,
    _In_ NTSTATUS Settle)
{
    if (!YdBeginTargetRemove(Adapter, Entry->TargetId, Settle)) {
        YdAddRemoveWaiter(&Adapter->Targets[Entry->TargetId], Entry);
        return FALSE;
    }

    (VOID)YdControllerTryFinish(Adapter, Entry->TargetId);
    return TRUE;
}

static
BOOLEAN
YdExecuteSystemRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB_ENTRY *Entry)
{
    YD_TARGET *target = &Adapter->Targets[Entry->TargetId];
    KIRQL oldIrql;
    BOOLEAN settle = FALSE;

    /* 只有已经枚举过、仍是 Ready 的实例才结算；新实例还没被枚举时忽略通知。 */
    KeAcquireSpinLock(&target->Lock, &oldIrql);
    if ((target->Lifecycle == YdLifecycleReady) &&
        target->Configured &&
        target->SystemConfirmed) {
        settle = TRUE;
    }
    KeReleaseSpinLock(&target->Lock, oldIrql);

    if (!settle) {
        return TRUE;
    }

    YdEventLatchTargetRemoved(target);

    return YdExecuteRemove(Adapter, Entry, STATUS_DEVICE_NOT_CONNECTED);
}

static
BOOLEAN
YdExecuteRemoveAllTarget(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB_ENTRY *Entry,
    _In_ NTSTATUS Settle)
{
    YD_TARGET *target = &Adapter->Targets[Entry->TargetId];
    KIRQL oldIrql;
    YD_LIFECYCLE lifecycle;

    KeAcquireSpinLock(&target->Lock, &oldIrql);
    lifecycle = target->Lifecycle;
    KeReleaseSpinLock(&target->Lock, oldIrql);

    if (lifecycle == YdLifecycleReady) {
        if (!YdBeginTargetRemove(Adapter, Entry->TargetId, Settle)) {
            YdAddRemoveWaiter(target, Entry);
            return FALSE;
        }

        (VOID)YdControllerTryFinish(Adapter, Entry->TargetId);
        return TRUE;
    }

    if (lifecycle == YdLifecycleRemoving) {
        /* 前一个作业已经在拆这一盘：等它收口，RemoveAll 的完成要覆盖它。 */
        YdAddRemoveWaiter(target, Entry);
        return FALSE;
    }

    /* Empty：没有可拆的。 */
    return TRUE;
}

/* 取该 target 的下一条作业；调用方保证 entry 就是队头。 */
static
VOID
YdPopEntry(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_JOB_ENTRY *Entry)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    RemoveEntryList(&Entry->Link);
    KeReleaseSpinLock(&Target->Lock, oldIrql);
}

/* 一条作业的前置：返回 0 = 现在执行，1 = 留队等待，2 = 确定失败。
   WaitStatus 用于失败分支。 */
#define YD_JOB_GO       0
#define YD_JOB_WAIT     1
#define YD_JOB_FAIL     2

static
ULONG
YdJobPrecondition(
    _In_ YD_JOB *Job,
    _In_ YD_LIFECYCLE Lifecycle,
    _Out_ NTSTATUS *FailStatus)
{
    *FailStatus = STATUS_SUCCESS;

    switch (Job->Kind) {
    case YdJobCreate:
        if (Lifecycle == YdLifecycleEmpty) {
            return YD_JOB_GO;
        }
        if (Lifecycle == YdLifecycleReady) {
            *FailStatus = STATUS_OBJECT_NAME_COLLISION;
            return YD_JOB_FAIL;
        }
        /* Removing：前面的拆除还没收口，保序等它。 */
        return YD_JOB_WAIT;

    case YdJobRemove:
        if (Lifecycle == YdLifecycleReady) {
            return YD_JOB_GO;
        }
        /* Empty / Removing：盘已经不在了。契约要求 NOT_FOUND，不留队等死。 */
        *FailStatus = STATUS_NOT_FOUND;
        return YD_JOB_FAIL;

    case YdJobRemoveAll:
    case YdJobSystemRemove:
        return YD_JOB_GO;

    default:
        *FailStatus = STATUS_INVALID_DEVICE_REQUEST;
        return YD_JOB_FAIL;
    }
}

/* ------------------------------------------------------------------ */
/* 停止                                                                 */
/* ------------------------------------------------------------------ */

static
VOID
YdControllerDrainJobs(
    _Inout_ YD_ADAPTER *Adapter)
{
    ULONG index;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YD_TARGET *target = &Adapter->Targets[index];
        KIRQL oldIrql;

        for (;;) {
            YD_JOB_ENTRY *entry = NULL;

            KeAcquireSpinLock(&target->Lock, &oldIrql);
            if (!IsListEmpty(&target->JobQueue)) {
                PLIST_ENTRY link = RemoveHeadList(&target->JobQueue);
                entry = CONTAINING_RECORD(link, YD_JOB_ENTRY, Link);
            }
            KeReleaseSpinLock(&target->Lock, oldIrql);

            if (entry == NULL) {
                break;
            }
            YdJobEntryDone(Adapter, entry, STATUS_CANCELLED);
        }

        for (;;) {
            YD_JOB_ENTRY *entry = NULL;

            KeAcquireSpinLock(&target->Lock, &oldIrql);
            if (!IsListEmpty(&target->RemoveWaiters)) {
                PLIST_ENTRY link = RemoveHeadList(&target->RemoveWaiters);
                entry = CONTAINING_RECORD(link, YD_JOB_ENTRY, Link);
            }
            KeReleaseSpinLock(&target->Lock, oldIrql);

            if (entry == NULL) {
                break;
            }
            YdJobEntryDone(Adapter, entry, STATUS_CANCELLED);
        }
    }
}

VOID
YdControllerStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    InterlockedExchange(&Adapter->Stop, 1);
    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);

    /* 等正在入队的提交退出：之后再排空，队列里不会留下无主的作业。 */
    KeWaitForSingleObject(&Adapter->SubmitsIdle,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);

    if (Adapter->ControllerThread != NULL) {
        YD_TRACE_ON("CTLSTOP:wait");
        KeWaitForSingleObject(Adapter->ControllerThread, Executive, KernelMode, FALSE, NULL);
        YD_TRACE_ON("CTLSTOP:joined");

        ObDereferenceObject(Adapter->ControllerThread);
        Adapter->ControllerThread = NULL;
    }

    /* 卸载前不再执行生命周期作业：把排着的作业按取消完成，不留 SRB。 */
    YdControllerDrainJobs(Adapter);
    YD_TRACE_ON("CTLSTOP:exit");
}

/* ------------------------------------------------------------------ */
/* 主循环                                                               */
/* ------------------------------------------------------------------ */

static
VOID
YdControllerThreadRoutine(
    _In_ PVOID Context)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)Context;

    for (;;) {
        KeWaitForSingleObject(&adapter->ControllerWake, Executive, KernelMode, FALSE, NULL);

        if (InterlockedCompareExchange(&adapter->Stop, 0, 0) != 0) {
            break;
        }

        for (;;) {
            BOOLEAN progressed = FALSE;
            ULONG index;

            if (InterlockedCompareExchange(&adapter->Stop, 0, 0) != 0) {
                break;
            }

            /* 先收位：模块可能在上一次执行期间报了 Terminated。 */
            for (index = 0; index < YD_MAX_TARGETS; index++) {
                if (YdControllerTryFinish(adapter, index)) {
                    progressed = TRUE;
                }
            }

            /* 再按 target 推进队列；同一 target 的队头不满足前置就整条留队。 */
            for (index = 0; index < YD_MAX_TARGETS; index++) {
                YD_TARGET *target = &adapter->Targets[index];

                for (;;) {
                    YD_JOB_ENTRY *entry;
                    YD_JOB *job;
                    YD_LIFECYCLE lifecycle;
                    KIRQL oldIrql;
                    NTSTATUS failStatus = STATUS_SUCCESS;
                    ULONG decision;

                    KeAcquireSpinLock(&target->Lock, &oldIrql);
                    if (IsListEmpty(&target->JobQueue)) {
                        KeReleaseSpinLock(&target->Lock, oldIrql);
                        break;
                    }
                    entry = CONTAINING_RECORD(target->JobQueue.Flink, YD_JOB_ENTRY, Link);
                    job = entry->Job;
                    lifecycle = target->Lifecycle;
                    KeReleaseSpinLock(&target->Lock, oldIrql);

                    /* 关闭闸门：作业带的会话号必须仍是当前会话。
                       RemoveAll 的关闭清扫作业豁免。 */
                    if (!job->CloseSession &&
                        (job->Kind != YdJobSystemRemove) &&
                        !YdSessionIsCurrent(adapter, job->SessionId)) {
                        YdPopEntry(target, entry);
                        YdJobEntryDone(adapter, entry, STATUS_DELETE_PENDING);
                        progressed = TRUE;
                        continue;
                    }

                    decision = YdJobPrecondition(job, lifecycle, &failStatus);

                    if (decision == YD_JOB_WAIT) {
                        /* 同一 target 保序：后面的作业也不能越过它。 */
                        break;
                    }

                    YdPopEntry(target, entry);

                    if (decision == YD_JOB_FAIL) {
                        YdJobEntryDone(adapter, entry, failStatus);
                        progressed = TRUE;
                        continue;
                    }

                    switch (job->Kind) {
                    case YdJobCreate:
                    {
                        NTSTATUS status = YdExecuteCreate(adapter, job);
                        YdJobEntryDone(adapter, entry, status);
                        break;
                    }

                    case YdJobRemove:
                        if (YdExecuteRemove(adapter, entry, STATUS_DEVICE_NOT_CONNECTED)) {
                            YdJobEntryDone(adapter, entry, STATUS_SUCCESS);
                        }
                        break;

                    case YdJobSystemRemove:
                        if (YdExecuteSystemRemove(adapter, entry)) {
                            YdJobEntryDone(adapter, entry, STATUS_SUCCESS);
                        }
                        break;

                    case YdJobRemoveAll:
                    {
                        NTSTATUS settle = job->CloseSession
                            ? STATUS_CANCELLED
                            : STATUS_DEVICE_NOT_CONNECTED;

                        if (YdExecuteRemoveAllTarget(adapter, entry, settle)) {
                            YdJobEntryDone(adapter, entry, STATUS_SUCCESS);
                        }
                        break;
                    }

                    default:
                        YdJobEntryDone(adapter, entry, STATUS_INVALID_DEVICE_REQUEST);
                        break;
                    }

                    progressed = TRUE;
                }
            }

            if (!progressed) {
                break;
            }
        }
    }

    YD_TRACE_ON("CTLW:exit");
    PsTerminateSystemThread(STATUS_SUCCESS);
}
