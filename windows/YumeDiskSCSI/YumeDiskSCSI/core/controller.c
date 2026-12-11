/*++
    core/controller.c - 控制器 worker。

    一个 PASSIVE、每 adapter 一个的线程，执行一条全局无界的生命周期 FIFO：
      - 建盘、删盘、RemoveAll、系统移除、系统弹出都是队列里的作业；
      - 同一时刻只执行一个作业；作业可以异步（拆除等 Terminated、弹出等应用
        ack），此时 CurrentJob 保持为该作业，控制器不取下一个；
      - 前置不满足就留在 CurrentJob 等下一次调度（Create 需要 Empty、Remove
        需要 Ready），确定失败才摘掉；
      - 拆除 = Lifecycle → REMOVING → 给数据 / 媒体两块模块各发一条关闭命令
        （不 join）→ 收齐 DATA / MEDIA 两个 Terminated 位 → FinishRemove；
      - 弹出分两段：控制器做 YdStateBeginEject（attempt、水位）后交给 flush
        worker 做排空 / 接管；flush worker 完成后置 EjectDone，控制器完成作业
        与 SRB。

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
    InitializeListHead(&Adapter->JobList);
    Adapter->CurrentJob = NULL;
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

    YdFree(Job);
}

/* 提交前的登记：停止方置 Stop 后等 SubmitsInFlight 归零，才不会出现
   “读到未停止、入队时控制器已经排空完”的孤儿作业。
   无论接受与否，调用方都必须配对调用 YdSubmitLeave。 */
static
BOOLEAN
YdSubmitEnter(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (InterlockedIncrement(&Adapter->SubmitsInFlight) == 1) {
        KeClearEvent(&Adapter->SubmitsIdle);
    }

    return (InterlockedCompareExchange(&Adapter->Stop, 0, 0) == 0);
}

static
VOID
YdSubmitLeave(
    _Inout_ YD_ADAPTER *Adapter)
{
    if (InterlockedDecrement(&Adapter->SubmitsInFlight) == 0) {
        KeSetEvent(&Adapter->SubmitsIdle, IO_NO_INCREMENT, FALSE);
    }
}

static
BOOLEAN
YdJobTargetValid(
    _In_ YD_JOB *Job)
{
    return (Job->Kind == YdJobRemoveAll) || (Job->TargetId <= YD_MAX_USABLE_TARGET);
}

NTSTATUS
YdControllerSubmitJob(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_JOB *Job)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    if (!YdJobTargetValid(Job)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!YdSubmitEnter(Adapter)) {
        YdSubmitLeave(Adapter);
        return STATUS_DELETE_PENDING;
    }

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    InsertTailList(&Adapter->JobList, &Job->Link);
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);

    YdSubmitLeave(Adapter);
    return status;
}

/* 系统侧受理：PnP 移除与安全弹出在队列非空时回 BUSY，由端口重试；只有队列
   完全空闲（没有当前作业、JobList 为空）才入队。检查与入队在同一临界区，
   避免两个并发受理都看到“空队列”。 */
NTSTATUS
YdControllerSubmitIfIdle(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_JOB *Job)
{
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    if (!YdJobTargetValid(Job)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!YdSubmitEnter(Adapter)) {
        YdSubmitLeave(Adapter);
        return STATUS_DELETE_PENDING;
    }

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    if ((Adapter->CurrentJob != NULL) || !IsListEmpty(&Adapter->JobList)) {
        status = STATUS_DEVICE_BUSY;
    } else {
        InsertTailList(&Adapter->JobList, &Job->Link);
    }
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    if (status == STATUS_SUCCESS) {
        KeSetEvent(&Adapter->ControllerWake, IO_NO_INCREMENT, FALSE);
    }

    YdSubmitLeave(Adapter);
    return status;
}

/* 队列非空 = 有当前作业或还有排队的作业。弹出受理用它决定是否回 BUSY。 */
BOOLEAN
YdControllerQueueBusy(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;
    BOOLEAN busy;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    busy = (Adapter->CurrentJob != NULL) || !IsListEmpty(&Adapter->JobList);
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    return busy;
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

/* 完成当前作业：先摘掉 CurrentJob，再在锁外完成 SRB / 唤醒等待方。 */
static
VOID
YdJobFinish(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job,
    _In_ NTSTATUS Status)
{
    KIRQL oldIrql;

    Job->Result = Status;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    if (Adapter->CurrentJob == Job) {
        Adapter->CurrentJob = NULL;
    }
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    YdJobComplete(Adapter, Job);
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

/* 两个模块都报过 Terminated 且仍在拆除 → FinishRemove。返回 TRUE 表示已经收口。 */
static
BOOLEAN
YdControllerTryFinish(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    YdHarvestTerminated(Adapter, TargetId);

    if ((Adapter->TargetTerminated[TargetId] & YD_EVT_ALL_TERMINATED) !=
        YD_EVT_ALL_TERMINATED) {
        return FALSE;
    }

    if (!YdStateFinishRemove(&Adapter->Targets[TargetId])) {
        return FALSE;
    }

    YdAdapterBusChange(Adapter, TargetId);
    return TRUE;
}

/* 拆除两段式的前两段：状态表 → REMOVING，然后给两块模块各发一条关闭命令。
   返回 FALSE 表示目标已经不在 Ready、没有开始拆除。 */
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
        return FALSE;
    }

    YD_TRACE_ARG("RM:begin", TargetId);

    /* 本次拆除从零开始：上一代收口时两个位都已取走，不会残留。 */
    Adapter->TargetTerminated[TargetId] = 0;

    YdMediaBeginClose(target, Settle);
    YdDataClose(target, Settle);

    YdHarvestTerminated(Adapter, TargetId);

    return TRUE;
}

static
VOID
YdJobSetPending(
    _Inout_ YD_JOB *Job,
    _In_ ULONG TargetId)
{
    Job->PendingTargets[TargetId / 64] |= (1ULL << (TargetId % 64));
}

static
BOOLEAN
YdJobHasPending(
    _In_ const YD_JOB *Job)
{
    ULONG word;

    for (word = 0; word < YD_JOB_TARGET_WORDS; word++) {
        if (Job->PendingTargets[word] != 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/* 开始拆一个 target，并把它记进作业的等待位图（还没收口时）。
   返回 TRUE 表示这个 target 已经收口（或没有可拆的）。 */
static
BOOLEAN
YdStartTargetRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job,
    _In_ ULONG TargetId,
    _In_ NTSTATUS Settle)
{
    if (!YdBeginTargetRemove(Adapter, TargetId, Settle)) {
        return TRUE;
    }

    if (!YdControllerTryFinish(Adapter, TargetId)) {
        YdJobSetPending(Job, TargetId);
        return FALSE;
    }

    return TRUE;
}

/* 推进当前拆除作业：逐个 target 收位。返回 TRUE 表示全部收口。 */
static
BOOLEAN
YdJobAdvanceRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    ULONG word;
    ULONG bit;
    BOOLEAN pending = FALSE;

    for (word = 0; word < YD_JOB_TARGET_WORDS; word++) {
        for (bit = 0; bit < 64; bit++) {
            ULONG targetId = word * 64 + bit;

            if (targetId >= YD_MAX_TARGETS) {
                break;
            }
            if ((Job->PendingTargets[word] & (1ULL << bit)) == 0) {
                continue;
            }

            if (YdControllerTryFinish(Adapter, targetId)) {
                Job->PendingTargets[word] &= ~(1ULL << bit);
            } else {
                pending = TRUE;
            }
        }
    }

    return !pending;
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

/* 只有已经枚举过、仍是 Ready 的实例才结算；新实例还没被枚举时忽略通知。 */
static
BOOLEAN
YdSystemRemoveSettles(
    _Inout_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    BOOLEAN settle = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if ((Target->Lifecycle == YdLifecycleReady) &&
        Target->Configured &&
        Target->SystemConfirmed) {
        settle = TRUE;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    return settle;
}

static
BOOLEAN
YdExecuteSystemRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    if (!YdSystemRemoveSettles(&Adapter->Targets[Job->TargetId])) {
        return TRUE;
    }

    /* 记录先走会话通道（不丢），再拆 target；TargetRemovedPending 随记录
       一直保留到应用取走。 */
    YdEventPostTargetRemoved(Adapter, Job->TargetId);

    return YdStartTargetRemove(Adapter,
                               Job,
                               Job->TargetId,
                               STATUS_DEVICE_NOT_CONNECTED);
}

static
BOOLEAN
YdExecuteRemoveAll(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job)
{
    NTSTATUS settle = Job->CloseSession
        ? STATUS_CANCELLED
        : STATUS_DEVICE_NOT_CONNECTED;
    ULONG index;
    BOOLEAN done = TRUE;

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        /* 全局单作业模型下，别的作业不可能把 target 留在 Removing。 */
        if (YdStateGetLifecycle(&Adapter->Targets[index]) != YdLifecycleReady) {
            continue;
        }

        if (!YdStartTargetRemove(Adapter, Job, index, settle)) {
            done = FALSE;
        }
    }

    return done;
}

/* 弹出第一段：置 attempt / 水位，然后把排空与接管交给 flush worker。
   返回 TRUE 表示没有要等的东西。 */
static
BOOLEAN
YdExecuteEject(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ YD_JOB *Job,
    _Out_ NTSTATUS *Status)
{
    YD_TARGET *target = &Adapter->Targets[Job->TargetId];
    YD_FLUSH_JOB *flush;

    *Status = STATUS_SUCCESS;

    YdStateBeginEject(target, &Job->Attempt, &Job->Watermark);

    if (Job->NoFlush) {
        /* NO_FLUSH / IMMED：不排空、不接管，直接成功；EjectPending 按现有
           契约保留到 target 被移除或重置。 */
        return TRUE;
    }

    flush = YdFlushJobAllocate(Adapter);
    if (flush == NULL) {
        YdStateFinishEject(target, FALSE);
        *Status = STATUS_INSUFFICIENT_RESOURCES;
        return FALSE;
    }

    RtlZeroMemory(flush, sizeof(*flush));
    flush->Kind = YdFlushKindEject;
    flush->TargetId = Job->TargetId;
    flush->Attempt = Job->Attempt;
    flush->EjectWatermark = Job->Watermark;
    flush->Owner = Job;
    flush->Targets[Job->TargetId / 32] |= (1UL << (Job->TargetId % 32));

    (VOID)YdFlushSubmit(Adapter, flush);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 前置与推进                                                           */
/* ------------------------------------------------------------------ */

#define YD_JOB_GO       0
#define YD_JOB_WAIT     1
#define YD_JOB_FAIL     2

static
ULONG
YdJobPrecondition(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_JOB *Job,
    _Out_ NTSTATUS *FailStatus)
{
    YD_LIFECYCLE lifecycle;

    *FailStatus = STATUS_SUCCESS;

    switch (Job->Kind) {
    case YdJobCreate:
        lifecycle = YdStateGetLifecycle(&Adapter->Targets[Job->TargetId]);

        if (lifecycle == YdLifecycleEmpty) {
            /* 该 target 的系统移除记录还没被应用取走：只拒绝这一个 target。 */
            if (YdEventTargetRemovedPending(Adapter, Job->TargetId)) {
                *FailStatus = STATUS_DELETE_PENDING;
                return YD_JOB_FAIL;
            }
            return YD_JOB_GO;
        }
        if (lifecycle == YdLifecycleReady) {
            *FailStatus = STATUS_OBJECT_NAME_COLLISION;
            return YD_JOB_FAIL;
        }
        /* Removing：前面的拆除还没收口，留在队头等它（防御；单作业模型下
           拆除作业就是当前作业，队头不会是 Create）。 */
        return YD_JOB_WAIT;

    case YdJobRemove:
        lifecycle = YdStateGetLifecycle(&Adapter->Targets[Job->TargetId]);
        if (lifecycle == YdLifecycleReady) {
            return YD_JOB_GO;
        }
        /* Empty / Removing：盘已经不在了。契约要求 NOT_FOUND。 */
        *FailStatus = STATUS_NOT_FOUND;
        return YD_JOB_FAIL;

    case YdJobEject:
        lifecycle = YdStateGetLifecycle(&Adapter->Targets[Job->TargetId]);
        if (lifecycle == YdLifecycleReady) {
            return YD_JOB_GO;
        }
        /* 受理后到执行之间盘被拆掉了：弹出没有对象。 */
        *FailStatus = STATUS_DEVICE_NOT_CONNECTED;
        return YD_JOB_FAIL;

    case YdJobRemoveAll:
    case YdJobSystemRemove:
        return YD_JOB_GO;

    default:
        *FailStatus = STATUS_INVALID_DEVICE_REQUEST;
        return YD_JOB_FAIL;
    }
}

/* 会话闸门：作业带的会话号必须仍是当前会话。关闭清扫作业与系统作业豁免。 */
static
BOOLEAN
YdJobSessionCurrent(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ YD_JOB *Job)
{
    if (Job->CloseSession ||
        (Job->Kind == YdJobSystemRemove) ||
        (Job->Kind == YdJobEject)) {
        return TRUE;
    }

    return YdSessionIsCurrent(Adapter, Job->SessionId);
}

/* 一步：取作业 / 推进当前作业。返回 TRUE 表示状态有变化，调用方可以再来一步。 */
static
BOOLEAN
YdControllerStep(
    _Inout_ YD_ADAPTER *Adapter)
{
    YD_JOB *job;
    KIRQL oldIrql;
    ULONG decision;
    NTSTATUS status = STATUS_SUCCESS;

    KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
    job = Adapter->CurrentJob;
    if ((job == NULL) && !IsListEmpty(&Adapter->JobList)) {
        PLIST_ENTRY link = RemoveHeadList(&Adapter->JobList);

        job = CONTAINING_RECORD(link, YD_JOB, Link);
        Adapter->CurrentJob = job;
    }
    KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

    if (job == NULL) {
        return FALSE;
    }

    /* --- 已经在执行的异步作业：推进点在这里。 --- */
    if (job->Started) {
        if (job->Kind == YdJobEject) {
            if (InterlockedCompareExchange(&job->EjectDone, 0, 0) == 0) {
                return FALSE;
            }
            YdJobFinish(Adapter, job, job->Result);
            return TRUE;
        }

        if (YdJobAdvanceRemove(Adapter, job)) {
            YdJobFinish(Adapter, job, STATUS_SUCCESS);
            return TRUE;
        }
        return FALSE;
    }

    /* --- 会话闸门。 --- */
    if (!YdJobSessionCurrent(Adapter, job)) {
        YdJobFinish(Adapter, job, STATUS_DELETE_PENDING);
        return TRUE;
    }

    /* --- 前置：不满足就留在当前位，下一次调度再看。 --- */
    decision = YdJobPrecondition(Adapter, job, &status);
    if (decision == YD_JOB_WAIT) {
        return FALSE;
    }
    if (decision == YD_JOB_FAIL) {
        YdJobFinish(Adapter, job, status);
        return TRUE;
    }

    job->Started = TRUE;

    switch (job->Kind) {
    case YdJobCreate:
        status = YdExecuteCreate(Adapter, job);
        YdJobFinish(Adapter, job, status);
        return TRUE;

    case YdJobRemove:
        if (YdStartTargetRemove(Adapter, job, job->TargetId,
                                STATUS_DEVICE_NOT_CONNECTED)) {
            YdJobFinish(Adapter, job, STATUS_SUCCESS);
            return TRUE;
        }
        return FALSE;

    case YdJobSystemRemove:
        if (YdExecuteSystemRemove(Adapter, job)) {
            YdJobFinish(Adapter, job, STATUS_SUCCESS);
            return TRUE;
        }
        return FALSE;

    case YdJobRemoveAll:
        if (YdExecuteRemoveAll(Adapter, job)) {
            YdJobFinish(Adapter, job, STATUS_SUCCESS);
            return TRUE;
        }
        return FALSE;

    case YdJobEject:
        if (YdExecuteEject(Adapter, job, &status)) {
            YdJobFinish(Adapter, job, STATUS_SUCCESS);
            return TRUE;
        }
        if (!NT_SUCCESS(status)) {
            YdJobFinish(Adapter, job, status);
            return TRUE;
        }
        /* 已交给 flush worker：作业保持为当前，等 EjectDone。 */
        return TRUE;

    default:
        YdJobFinish(Adapter, job, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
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
    YD_JOB *job;
    KIRQL oldIrql;

    for (;;) {
        KeAcquireSpinLock(&Adapter->AdapterLock, &oldIrql);
        job = Adapter->CurrentJob;
        if (job != NULL) {
            Adapter->CurrentJob = NULL;
        } else if (!IsListEmpty(&Adapter->JobList)) {
            PLIST_ENTRY link = RemoveHeadList(&Adapter->JobList);

            job = CONTAINING_RECORD(link, YD_JOB, Link);
        }
        KeReleaseSpinLock(&Adapter->AdapterLock, oldIrql);

        if (job == NULL) {
            break;
        }

        job->Result = STATUS_CANCELLED;
        YdJobComplete(Adapter, job);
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

    /* 卸载前不再执行生命周期作业：把当前作业与排着的作业按取消完成，不留 SRB。 */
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
            if (InterlockedCompareExchange(&adapter->Stop, 0, 0) != 0) {
                break;
            }
            if (!YdControllerStep(adapter)) {
                break;
            }
        }
    }

    YD_TRACE_ON("CTLW:exit");
    PsTerminateSystemThread(STATUS_SUCCESS);
}
