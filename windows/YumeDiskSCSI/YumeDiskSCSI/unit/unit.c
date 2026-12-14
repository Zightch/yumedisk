/*++
    unit/unit.c - 单元状态：媒体、路径模式、开始/停止、UnitWatch、总线变化。

    单元状态单向推进：Creating -> Preparing -> Ready -> Removing -> Terminated。
    ConfigureUnit 只进入 Preparing，PrepareReady 成功后由 unit/prepare.c 推进到
    Ready 并发总线变化。安全弹出是 Ready 的子状态（EjectPending），受理时置位，
    成功或失败都清除；失败后单元保持 Ready 并重新接受新写，可重试或转冷拔。

    所有状态读写都在 Unit->Lock 里；拆除与 StopMedia 在 PASSIVE 上做映射/
    解映射，并且不持锁等待。
--*/

#include "../core/defs.h"

static
VOID
YdUnitTakeWatchLocked(
    _Inout_ YD_UNIT *Unit,
    _Out_ YD_WATCH *Watch)
{
    *Watch = Unit->Watch;
    Unit->Watch.Pending = FALSE;
    Unit->Watch.CompletionContext = 0;
    Unit->Watch.Token = 0;
    Unit->Watch.CompletionRoutine = 0;
}

static
VOID
YdUnitCompleteWatch(
    _In_ const YD_WATCH *Watch,
    _In_ NTSTATUS Status)
{
    if (!Watch->Pending) {
        return;
    }
    if (Watch->CompletionRoutine != 0) {
        PYUMEDISK_CONTROL_COMPLETE_ROUTINE routine =
            (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)Watch->CompletionRoutine;
        routine(Watch->CompletionContext, Watch->Token, Status);
    }
}

/* 锁外的拷贝与页内联拷贝都归零后才允许解映射/释放单元。PASSIVE。 */
static
VOID
YdUnitWaitDataIdle(
    _Inout_ YD_UNIT *Unit)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KEVENT *objects[2];

    objects[0] = &adapter->FlushProgress;
    objects[1] = &adapter->FlushExit;

    for (;;) {
        KIRQL oldIrql;
        BOOLEAN idle;

        KeClearEvent(&adapter->FlushProgress);

        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        idle = (Unit->Reads == 0) &&
               (Unit->Writes == 0) &&
               (Unit->PageWrites == 0);
        KeReleaseSpinLock(&Unit->Lock, oldIrql);

        if (idle) {
            return;
        }
        if (adapter->FlushStop != 0) {
            return;
        }

        (VOID)KeWaitForMultipleObjects(2,
                                       (PVOID *)objects,
                                       WaitAny,
                                       Executive,
                                       KernelMode,
                                       FALSE,
                                       NULL,
                                       NULL);
    }
}

/* 停止媒体、清视图、清数据面。UnitWatch 只捕获到 Watch 里，由调用方在
   释放 LifecycleMutex 之后再完成，避免在持锁区间调用 KMDF 回调。PASSIVE。 */
static
VOID
YdUnitStopMedia(
    _Inout_ YD_UNIT *Unit,
    _In_ BOOLEAN NotifyBusChange,
    _Out_ YD_WATCH *Watch)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    YD_VIEW view;
    LIST_ENTRY doneReadBatches;
    LIST_ENTRY doneReadJobs;
    LIST_ENTRY doneWriteBatches;
    LIST_ENTRY doneWriteJobs;
    KIRQL oldIrql;

    InitializeListHead(&doneReadBatches);
    InitializeListHead(&doneReadJobs);
    InitializeListHead(&doneWriteBatches);
    InitializeListHead(&doneWriteJobs);
    RtlZeroMemory(&view, sizeof(view));
    RtlZeroMemory(Watch, sizeof(*Watch));

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    Unit->State = YdUnitRemoving;
    Unit->EjectPending = FALSE;
    Unit->EjectActive = FALSE;
    Unit->StopAckWaiting = FALSE;

    YdReadSweepLocked(Unit, STATUS_CANCELLED, &doneReadBatches, &doneReadJobs);
    YdWriteSweepLocked(Unit, STATUS_CANCELLED, &doneWriteBatches, &doneWriteJobs);

    YdUnitTakeWatchLocked(Unit, Watch);

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    /*
     * 页 worker 先退出：它可能还在拷贝或持有请求队列。退出前把未执行请求
     * 以 CANCELLED 完成，退出后不再访问视图；这里之后才允许解映射。
     */
    YdPageStop(Unit);

    /* 等锁外拷贝落地，之后才解除 rundown 并解映射。 */
    YdUnitWaitDataIdle(Unit);

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    view = Unit->View;
    RtlZeroMemory(&Unit->View, sizeof(Unit->View));
    Unit->State = YdUnitTerminated;
    Unit->MediaPresent = FALSE;
    Unit->UaPending = FALSE;
    Unit->Mode = YdPathSlot;
    Unit->ReadOnly = FALSE;
    Unit->SectorSize = 0;
    Unit->SectorCount = 0;
    Unit->DiskSizeBytes = 0;
    Unit->AbortRequested = FALSE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (view.Base != 0) {
        ExWaitForRundownProtectionRelease(&Unit->Rundown);
        YdMediaUnmapView(&view);
        ExReInitializeRundownProtection(&Unit->Rundown);
    }

    YdReadCompleteRetired(&doneReadBatches);
    YdReadCompleteJobs(&doneReadJobs);
    YdWriteCompleteBatches(&doneWriteBatches);
    YdWriteCompleteJobs(&doneWriteJobs);

    if (NotifyBusChange) {
        YdAdapterBusChange(adapter);
    }

    KeClearEvent(&adapter->AbortEvent);
    KeClearEvent(&Unit->StopAckEvent);
}

VOID
YdUnitInit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_ADAPTER *Adapter)
{
    RtlZeroMemory(Unit, sizeof(*Unit));
    Unit->Adapter = Adapter;
    KeInitializeSpinLock(&Unit->Lock);
    Unit->State = YdUnitCreating;
    Unit->Mode = YdPathSlot;
    InitializeListHead(&Unit->PostedReadBatches);
    InitializeListHead(&Unit->PendingReadList);
    InitializeListHead(&Unit->PostedWriteBatches);
    InitializeListHead(&Unit->PendingWriteList);
    InitializeListHead(&Unit->WriteCloseList);
    InitializeListHead(&Unit->FlushList);
    InitializeListHead(&Unit->PageList);
    KeInitializeEvent(&Unit->StopAckEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Unit->PrepareDoneEvent, NotificationEvent, FALSE);
    ExInitializeRundownProtection(&Unit->Rundown);
}

VOID
YdUnitGetGeometry(
    _In_ YD_UNIT *Unit,
    _Out_ YD_GEOMETRY *Geometry)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    Geometry->SectorSize = Unit->SectorSize;
    Geometry->SectorCount = Unit->SectorCount;
    Geometry->ReadOnly = Unit->ReadOnly;
    Geometry->Present = Unit->MediaPresent && (Unit->State == YdUnitReady);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
}

BOOLEAN
YdUnitConsumeUa(
    _Inout_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN pending;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    pending = Unit->UaPending;
    Unit->UaPending = FALSE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return pending;
}

BOOLEAN
YdUnitIsPresent(
    _In_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN present;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    present = Unit->MediaPresent && (Unit->State == YdUnitReady);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return present;
}

BOOLEAN
YdUnitEjectPending(
    _In_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN pending;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    pending = Unit->EjectPending;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return pending;
}

BOOLEAN
YdUnitAbortRequested(
    _In_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN abort;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    abort = Unit->AbortRequested;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return abort;
}

VOID
YdUnitSignalProgress(
    _In_ YD_UNIT *Unit)
{
    KeSetEvent(&Unit->Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
}

/* ------------------------------------------------------------------ */
/* ConfigureUnit：媒体到达                                              */
/* ------------------------------------------------------------------ */

NTSTATUS
YdUnitConfigure(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ const YUMEDISK_CONFIGURE_UNIT *Configure)
{
    YD_UNIT *unit = &Adapter->Unit;
    YD_VIEW view;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN page;
    BOOLEAN busy;
    KIRQL oldIrql;

    RtlZeroMemory(&view, sizeof(view));

    if ((Configure->Flags & ~YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Configure->SectorSize == 0) || (Configure->SectorCount == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Configure->SectorCount > (MAXULONGLONG / Configure->SectorSize)) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Configure->SectorCount * Configure->SectorSize) != Configure->DiskSizeBytes) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Configure->DiskSizeBytes == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    page = ((Configure->Flags & YUMEDISK_CONFIGURE_UNIT_FLAG_PAGE) != 0);
    if (page) {
        if (Configure->MediaSection == 0) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    KeWaitForSingleObject(&Adapter->LifecycleMutex,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    busy = (unit->State != YdUnitCreating) ||
           (unit->View.Base != 0) ||
           !IsListEmpty(&unit->PendingReadList) ||
           !IsListEmpty(&unit->PostedReadBatches) ||
           !IsListEmpty(&unit->PendingWriteList) ||
           !IsListEmpty(&unit->PostedWriteBatches) ||
           !IsListEmpty(&unit->WriteCloseList) ||
           !IsListEmpty(&unit->FlushList) ||
           !IsListEmpty(&unit->PageList) ||
           (unit->FlushJobs != 0);
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (busy) {
        status = STATUS_DEVICE_BUSY;
        goto done;
    }

    if (page) {
        /* 槽路径完全不碰 section；页路径失败时 View 保持全 0。 */
        status = YdMediaMapView(unit,
                                (PVOID)(ULONG_PTR)Configure->MediaSection,
                                Configure->DiskSizeBytes,
                                &view);
        if (!NT_SUCCESS(status)) {
            goto done;
        }

        /*
         * 页 worker 是页路径单元自己的资源，只在这里创建。失败时视图在
         * done 处解映射，单元仍是 Creating（可以重新配置）。LifecycleMutex
         * 串行化了 Configure 与所有拆除路径，所以创建后状态不会再被别人推进。
         */
        status = YdPageStart(unit);
        if (!NT_SUCCESS(status)) {
            goto done;
        }
    }

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    if (unit->State != YdUnitCreating) {
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        status = STATUS_DEVICE_BUSY;
        goto done;
    }

    unit->Mode = page ? YdPathPage : YdPathSlot;
    unit->ReadOnly = (Configure->ReadOnly != 0);
    unit->SectorSize = Configure->SectorSize;
    unit->DiskHandle = Configure->DiskHandle;
    unit->SectorCount = Configure->SectorCount;
    unit->DiskSizeBytes = Configure->DiskSizeBytes;
    unit->View = view;
    RtlZeroMemory(&view, sizeof(view));
    unit->UaPending = TRUE;
    unit->EjectPending = FALSE;
    unit->EjectActive = FALSE;
    unit->StopAckWaiting = FALSE;
    unit->StopAckStatus = STATUS_SUCCESS;
    unit->AbortRequested = FALSE;
    unit->PageWrites = 0;
    unit->MediaPresent = TRUE;
    KeClearEvent(&unit->PrepareDoneEvent);
    unit->State = YdUnitPreparing;
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    /* 不在这里发总线变化：单元要等 PrepareReady 成功后才暴露。 */

done:
    KeReleaseMutex(&Adapter->LifecycleMutex, FALSE);

    if (view.Base != 0) {
        YdMediaUnmapView(&view);
    }

    return status;
}

/* ------------------------------------------------------------------ */
/* 冷拔 / Detach / 卸载：停止单元并完成 UnitWatch(CANCELLED)             */
/* ------------------------------------------------------------------ */

/* Preparing 期间收到系统移除：调用方先等 PrepareReady 结果再拆除；成功时
   单元先 Ready + 总线变化，再按待处理移除收尾。 */
BOOLEAN
YdUnitBeginRemoval(
    _Inout_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN wait;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    wait = (Unit->State == YdUnitPreparing);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    return wait;
}

/* 等 PrepareReady 结果；适配器停止也解除等待。PASSIVE。 */
VOID
YdUnitWaitPrepare(
    _Inout_ YD_UNIT *Unit)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KEVENT *objects[2];

    objects[0] = &Unit->PrepareDoneEvent;
    objects[1] = &adapter->PrepareStopEvent;
    (VOID)KeWaitForMultipleObjects(2,
                                   (PVOID *)objects,
                                   WaitAny,
                                   Executive,
                                   KernelMode,
                                   FALSE,
                                   NULL,
                                   NULL);
}

VOID
YdUnitTearDown(
    _Inout_ YD_UNIT *Unit,
    _In_ BOOLEAN NotifyBusChange)
{
    YD_ADAPTER *adapter = Unit->Adapter;

    KeWaitForSingleObject(&adapter->LifecycleMutex,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);
    YdUnitTearDownLocked(Unit, NotifyBusChange);
    KeReleaseMutex(&adapter->LifecycleMutex, FALSE);
}

/* 调用方持有 Adapter->LifecycleMutex。直连 RemoveUnit 入口已经先取锁。 */
VOID
YdUnitTearDownLocked(
    _Inout_ YD_UNIT *Unit,
    _In_ BOOLEAN NotifyBusChange)
{
    YD_ADAPTER *Adapter = Unit->Adapter;
    YD_WATCH watch;
    KIRQL oldIrql;
    BOOLEAN empty;
    BOOLEAN workerAlive;

    RtlZeroMemory(&watch, sizeof(watch));

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    empty = ((Unit->State == YdUnitCreating) ||
             (Unit->State == YdUnitTerminated)) &&
            (Unit->View.Base == 0) &&
            IsListEmpty(&Unit->PendingReadList) &&
            IsListEmpty(&Unit->PostedReadBatches) &&
            IsListEmpty(&Unit->PendingWriteList) &&
            IsListEmpty(&Unit->PostedWriteBatches) &&
            IsListEmpty(&Unit->FlushList) &&
            IsListEmpty(&Unit->PageList) &&
            (Unit->FlushJobs == 0);

    /* 拆除不再等宿主确认写事件的终态；宿主靠移除/关闭统一释放。 */
    YdWriteCloseSweepLocked(Unit);

    if (empty) {
        Unit->State = YdUnitTerminated;
        YdUnitTakeWatchLocked(Unit, &watch);
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        /* 单元没有媒体，但 page worker 线程仍要在这里收掉。 */
        YdPageStop(Unit);
        YdUnitCompleteWatch(&watch, STATUS_CANCELLED);
        return;
    }

    Unit->State = YdUnitRemoving;
    Unit->EjectPending = FALSE;
    Unit->StopAckWaiting = FALSE;
    Unit->StopAckStatus = STATUS_CANCELLED;
    Unit->AbortRequested = TRUE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    /* 唤醒可能在排水或等 ack 的 flush worker；它看到 Removing 后以取消收口。 */
    KeSetEvent(&Adapter->AbortEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Unit->StopAckEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);

    /*
     * RemoveUnit 等本单元自己的 flush/eject 作业全部执行完，再让数据面
     * 空闲判定去等拷贝；两者都由 AbortRequested 推进。
     */
    YdFlushWaitIdle(Unit);

    /* 页 worker 在 flush 排水之后停：排水期间它还要把在飞页写做完。 */
    YdPageStop(Unit);

    /* 提交与状态检查共用 Unit->Lock：置 Removing 之后不会再有新作业入队。 */
    workerAlive = (Adapter->FlushThread != NULL);
    if (workerAlive) {
        KeWaitForSingleObject(&Adapter->WorkerIdle,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }

    /* 安全弹出成功路径可能已经在 worker 里把单元停掉：此时只做幂等检查，
       不再重复扫数据或重复发总线变化。 */
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    empty = ((Unit->State == YdUnitCreating) ||
             (Unit->State == YdUnitTerminated)) &&
            (Unit->View.Base == 0) &&
            IsListEmpty(&Unit->PageList);
    if (empty) {
        Unit->State = YdUnitTerminated;
        YdUnitTakeWatchLocked(Unit, &watch);
        YdWriteCloseSweepLocked(Unit);
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!empty) {
        YdUnitStopMedia(Unit, NotifyBusChange, &watch);
    }

    YdUnitCompleteWatch(&watch, STATUS_CANCELLED);
}

/* ------------------------------------------------------------------ */
/* 安全弹出                                                             */
/* ------------------------------------------------------------------ */

BOOLEAN
YdUnitBeginEject(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    YD_ADAPTER *Adapter = Unit->Adapter;
    YD_FLUSH_JOB *job;
    KIRQL oldIrql;
    BOOLEAN accepted = FALSE;
    BOOLEAN notPresent = FALSE;
    BOOLEAN busy = FALSE;

    job = (YD_FLUSH_JOB *)YdAlloc(sizeof(YD_FLUSH_JOB), YD_TAG_JOB);
    if (job == NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdFlushKindEject;
    job->Srb = Srb;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if (Unit->State == YdUnitTerminated) {
        /* 已经移除：弹出视为已完成。 */
        notPresent = TRUE;
    } else if ((Unit->State != YdUnitReady) || Unit->EjectActive) {
        busy = TRUE;
    } else {
        Unit->EjectActive = TRUE;
        Unit->EjectPending = TRUE;
        Unit->StopAttempt++;
        job->Attempt = Unit->StopAttempt;
        job->Watermark = (ULONG64)InterlockedCompareExchange64(
            (volatile LONG64 *)&Adapter->NextEventId, 0, 0);
        YdFlushEnqueueLocked(Unit, job);
        accepted = TRUE;
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (notPresent) {
        YdFree(job);
        SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
        SrbSetScsiStatus(Srb, 0x00);
        return TRUE;
    }

    if (busy) {
        YdFree(job);
        SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
        SrbSetScsiStatus(Srb, 0x08);
        return TRUE;
    }

    if (!accepted) {
        YdFree(job);
        YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
    return FALSE;
}

/* 弹出终局：成功时先关门并完成系统 SRB，再停单元、发总线变化、完成 watch；
   失败时清 EjectPending、重新开门（State 保持 Ready），系统 SRB 失败，
   watch 保持挂起。 */
VOID
YdUnitEjectFinish(
    _Inout_ YD_UNIT *Unit,
    _Inout_opt_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN Success,
    _In_ NTSTATUS FailStatus)
{
    YD_ADAPTER *Adapter = Unit->Adapter;
    YD_WATCH watch;
    KIRQL oldIrql;

    RtlZeroMemory(&watch, sizeof(watch));

    if (!Success) {
        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        Unit->EjectActive = FALSE;
        Unit->EjectPending = FALSE;
        Unit->StopAckWaiting = FALSE;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);

        if (Srb != NULL) {
            YdSrbComplete(Adapter, Srb, FailStatus);
        }
        return;
    }

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    Unit->State = YdUnitRemoving;
    Unit->EjectPending = FALSE;
    Unit->EjectActive = FALSE;
    Unit->StopAckWaiting = FALSE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (Srb != NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
    }

    YdUnitStopMedia(Unit, TRUE, &watch);
    YdUnitCompleteWatch(&watch, STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* UnitWatch                                                            */
/* ------------------------------------------------------------------ */

NTSTATUS
YdUnitWatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ UINT64 CompletionRoutine)
{
    YD_UNIT *unit = &Adapter->Unit;
    ULONG payloadLength = 0;
    NTSTATUS status;
    KIRQL oldIrql;

    status = YdValidateHeader(Message, MessageSize, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if ((payloadLength != 0) ||
        (Message->Header.DiskHandle != YD_TARGET_ID) ||
        (MessageSize < YD_MESSAGE_BASE)) {
        return STATUS_INVALID_PARAMETER;
    }

    KeAcquireSpinLock(&unit->Lock, &oldIrql);

    if (unit->Watch.Pending) {
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    if ((unit->State != YdUnitPreparing) &&
        (unit->State != YdUnitReady)) {
        /* 单元已经停止或正在停止：watch 立即成立。 */
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        return STATUS_SUCCESS;
    }

    unit->Watch.Pending = TRUE;
    unit->Watch.CompletionContext = CompletionContext;
    unit->Watch.Token = Token;
    unit->Watch.CompletionRoutine = CompletionRoutine;

    KeReleaseSpinLock(&unit->Lock, oldIrql);
    return STATUS_PENDING;
}
