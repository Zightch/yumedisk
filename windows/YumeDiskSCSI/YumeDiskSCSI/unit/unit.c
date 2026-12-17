/*++
    unit/unit.c - 单元状态：媒体、路径模式、开始/停止、UnitWatch、总线变化。

    单元状态单向推进：Creating -> Preparing -> Ready -> Removing -> Terminated。
    ConfigureUnit 只进入 Preparing，PrepareReady 成功后由 unit/prepare.c 推进到
    Ready 并发总线变化。安全弹出是 Ready 的子状态（EjectPending），受理时置位，
    成功或失败都清除；失败后单元保持 Ready 并重新接受新写，可重试或转冷拔。

    所有状态读写都在 Unit->Lock 里；拆除与 StopMedia 在 PASSIVE 上做映射/
    解映射，并且不持锁等待。
--*/

#include "../adapter/adapter.h"
#include "../core/memory.h"
#include "../core/protocol.h"
#include "../media/media.h"
#include "../queue/lifecycle/flush.h"
#include "../queue/read/read.h"
#include "../queue/write/write.h"
#include "../scsi/sense.h"
#include "unit.h"

/* 锁外的拷贝与页内联拷贝都归零后才允许解映射/释放单元。PASSIVE。 */
static
VOID
YdUnitWaitDataIdle(
    _Inout_ YD_UNIT *Unit)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KIRQL oldIrql;

    /* The flush worker is already idle or is itself stopping this unit.
       FlushStop does not retire an in-progress copy. */
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    while (Unit->Reads || Unit->Writes || Unit->PageWrites) {
        KeClearEvent(&adapter->FlushProgress);
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        KeWaitForSingleObject(&adapter->FlushProgress, Executive, KernelMode, FALSE, NULL);
        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
}

/* Preparing may already own posted batches. Both failed preparation and
   normal removal detach them under Unit->Lock and complete outside it. */
typedef struct _YD_RETIRED_IO {
    LIST_ENTRY ReadBatches;
    LIST_ENTRY ReadJobs;
    LIST_ENTRY WriteBatches;
    LIST_ENTRY WriteJobs;
} YD_RETIRED_IO;

static VOID
YdUnitRetireIoLocked(_Inout_ YD_UNIT *Unit, _Out_ YD_RETIRED_IO *Done)
{
    InitializeListHead(&Done->ReadBatches);
    InitializeListHead(&Done->ReadJobs);
    InitializeListHead(&Done->WriteBatches);
    InitializeListHead(&Done->WriteJobs);
    YdReadSweepLocked(Unit, STATUS_CANCELLED, &Done->ReadBatches, &Done->ReadJobs);
    YdWriteSweepLocked(Unit, STATUS_CANCELLED, &Done->WriteBatches, &Done->WriteJobs);
}

static VOID
YdUnitCompleteRetired(_Inout_ YD_RETIRED_IO *Done)
{
    YdReadCompleteRetired(&Done->ReadBatches);
    YdReadCompleteJobs(&Done->ReadJobs);
    YdWriteCompleteBatches(&Done->WriteBatches);
    YdWriteCompleteJobs(&Done->WriteJobs);
}

BOOLEAN
YdUnitFinishPrepare(_Inout_ YD_UNIT *Unit, _In_ NTSTATUS Status)
{
    YD_RETIRED_IO retired;
    YD_COMPLETION watch;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    if (Unit->State != YdUnitPreparing) {
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return FALSE;
    }
    if (NT_SUCCESS(Status)) {
        Unit->State = YdUnitReady;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        return TRUE;
    }
    Unit->State = YdUnitTerminated;
    Unit->MediaPresent = FALSE;
    Unit->PrepareFailure = Status;
    watch = YdTakeCompletion(&Unit->Watch);
    YdUnitRetireIoLocked(Unit, &retired);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
    YdUnitCompleteRetired(&retired);
    /* A failed send has no PrepareReady IRP to wake the create owner. */
    YdComplete(watch, Status);
    return FALSE;
}

/* Both eject and removal close admission before reaching here. The flush
   worker owns a successful eject. Cold removal joins it before taking over. */
static VOID
YdUnitStopMedia(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange,
                _In_ NTSTATUS WatchStatus)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    YD_COMPLETION watch;
    YD_VIEW view;
    YD_RETIRED_IO retired;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    NT_ASSERT(Unit->State == YdUnitRemoving);
    YdUnitRetireIoLocked(Unit, &retired);
    watch = YdTakeCompletion(&Unit->Watch);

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

    YdUnitCompleteRetired(&retired);

    if (NotifyBusChange) {
        YdAdapterBusChange(adapter);
    }

    KeClearEvent(&adapter->AbortEvent);
    YdComplete(watch, WatchStatus);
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

/* Unit->Lock. WriteCloseList is handled separately. Configure rejects
   undelivered records, while removal discards them. */
static BOOLEAN
YdUnitHasMediaWorkLocked(_In_ const YD_UNIT *Unit)
{
    return (Unit->View.Base != 0) || (Unit->FlushJobs != 0) ||
           !IsListEmpty(&Unit->PendingReadList) || !IsListEmpty(&Unit->PostedReadBatches) ||
           !IsListEmpty(&Unit->PendingWriteList) || !IsListEmpty(&Unit->PostedWriteBatches) ||
           !IsListEmpty(&Unit->FlushList) || !IsListEmpty(&Unit->PageList);
}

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
    if (!Configure->StopRoutine || !Configure->StopCompleteRoutine ||
        !Configure->StopContext || !Configure->Generation ||
        !Configure->SectorSize || !Configure->SectorCount) {
        return STATUS_INVALID_PARAMETER;
    }
    /* KMDF owns the sector geometry contract. */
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
    busy = (unit->State != YdUnitCreating) || YdUnitHasMediaWorkLocked(unit) ||
           !IsListEmpty(&unit->WriteCloseList);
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
    unit->StopRoutine = (PYUMEDISK_STOP_ROUTINE)(ULONG_PTR)Configure->StopRoutine;
    unit->StopCompleteRoutine = (PYUMEDISK_CONTROL_COMPLETE_ROUTINE)(ULONG_PTR)Configure->StopCompleteRoutine;
    unit->StopContext = Configure->StopContext;
    unit->Generation = Configure->Generation;
    unit->SectorSize = Configure->SectorSize;
    unit->DiskHandle = Configure->DiskHandle;
    unit->SectorCount = Configure->SectorCount;
    unit->DiskSizeBytes = Configure->DiskSizeBytes;
    unit->View = view;
    RtlZeroMemory(&view, sizeof(view));
    unit->UaPending = TRUE;
    unit->EjectPending = FALSE;
    unit->AbortRequested = FALSE;
    unit->PageWrites = 0;
    unit->MediaPresent = TRUE;
    unit->PrepareFailure = STATUS_SUCCESS;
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

/* PnP 移除等待 PrepareReady 线程先发布结果；等待期间不持 LifecycleMutex。 */
VOID
YdUnitRemoveForPnp(
    _Inout_ YD_UNIT *Unit)
{
    KIRQL oldIrql;
    BOOLEAN wait;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    wait = (Unit->State == YdUnitPreparing);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (wait) {
        PVOID objects[] = { &Unit->PrepareDoneEvent, &Unit->Adapter->PrepareStopEvent };
        (VOID)KeWaitForMultipleObjects(RTL_NUMBER_OF(objects),
                                       objects,
                                       WaitAny,
                                       Executive,
                                       KernelMode,
                                       FALSE,
                                       NULL,
                                       NULL);
    }
    YdUnitTearDown(Unit, FALSE);
}

/* LifecycleMutex serializes configuration, cold removal and PnP. Eject runs
   on the flush worker, so wait for its decision before releasing media. */
static VOID
YdUnitTearDownLocked(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KIRQL oldIrql;
    BOOLEAN empty;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    empty = ((Unit->State == YdUnitCreating) || (Unit->State == YdUnitTerminated)) &&
            !YdUnitHasMediaWorkLocked(Unit);

    /* 拆除不再等宿主确认写事件的终态；宿主靠移除/关闭统一释放。 */
    YdWriteCloseSweepLocked(Unit);

    if (empty) {
        YD_COMPLETION watch = YdTakeCompletion(&Unit->Watch);
        Unit->State = YdUnitTerminated;
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        /* 单元没有媒体，但 page worker 线程仍要在这里收掉。 */
        YdPageStop(Unit);
        YdComplete(watch, STATUS_CANCELLED);
        return;
    }

    Unit->State = YdUnitRemoving;
    Unit->EjectPending = FALSE;
    Unit->AbortRequested = TRUE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    KeSetEvent(&adapter->AbortEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&adapter->FlushProgress, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&adapter->FlushWake, IO_NO_INCREMENT, FALSE);

    /* Keep the page worker alive for writes covered by a flush watermark. */
    YdFlushWaitIdle(Unit);

    /* A successful eject may already have released the view and watch. */
    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    empty = Unit->State == YdUnitTerminated;
    if (empty) {
        NT_ASSERT(Unit->Watch.Routine == NULL && Unit->View.Base == 0);
        YdWriteCloseSweepLocked(Unit);
    }
    KeReleaseSpinLock(&Unit->Lock, oldIrql);
    if (!empty) {
        YdUnitStopMedia(Unit, NotifyBusChange, STATUS_CANCELLED);
    }
}

VOID
YdUnitTearDown(_Inout_ YD_UNIT *Unit, _In_ BOOLEAN NotifyBusChange)
{
    YD_ADAPTER *adapter = Unit->Adapter;
    KeWaitForSingleObject(&adapter->LifecycleMutex, Executive, KernelMode, FALSE, NULL);
    YdUnitTearDownLocked(Unit, NotifyBusChange);
    KeReleaseMutex(&adapter->LifecycleMutex, FALSE);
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
    BOOLEAN terminated;

    job = (YD_FLUSH_JOB *)YdAlloc(sizeof(YD_FLUSH_JOB), YD_TAG_JOB);
    if (job == NULL) {
        YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
        return FALSE;
    }

    RtlZeroMemory(job, sizeof(*job));
    /* Include queue residence and drain in the SRB budget. Keep 250 ms
       for completion. A missing class timeout uses the local phase caps. */
    job->Deadline = Srb->TimeOutValue
        ? KeQueryUnbiasedInterruptTime() + (UINT64)Srb->TimeOutValue * 10000000ull - 2500000ull
        : MAXULONGLONG;
    job->Kind = YdFlushKindEject;
    job->Srb = Srb;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    job->PowerEpoch = ReadAcquire(&Adapter->PowerEpoch);
    if ((job->PowerEpoch & 1) || Unit->State != YdUnitReady || Unit->EjectPending || Adapter->FlushStop) {
        terminated = (Unit->State == YdUnitTerminated);
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
        YdFree(job);
        /* 已经移除的盘视为弹出成功，其余未就绪或正在弹出的盘返回忙。 */
        SrbSetSrbStatus(Srb, terminated ? SRB_STATUS_SUCCESS : SRB_STATUS_BUSY);
        SrbSetScsiStatus(Srb, terminated ? 0x00 : 0x08);
        return TRUE;
    }

    Unit->EjectPending = TRUE;
    if (++Unit->StopAttempt == 0) ++Unit->StopAttempt;
    job->Attempt = Unit->StopAttempt;
    YdFlushEnqueueLocked(Unit, job);
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    KeSetEvent(&Adapter->FlushWake, IO_NO_INCREMENT, FALSE);
    return FALSE;
}

/* 同意答复和 SRB 共用这一次裁决。成功后单元只会继续拆除。
   失败时只释放弹出占用，不覆盖冷拔已设置的 Removing。 */
VOID
YdUnitEjectFinish(
    _Inout_ YD_UNIT *Unit,
    _In_ const YD_FLUSH_JOB *Job,
    _In_ YD_COMPLETION Reply,
    _In_ NTSTATUS Status)
{
    YD_ADAPTER *Adapter = Unit->Adapter;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    if (Unit->State != YdUnitReady || Unit->AbortRequested || Adapter->FlushStop ||
        Job->PowerEpoch != ReadAcquire(&Adapter->PowerEpoch)) {
        Status = STATUS_CANCELLED;
    }
    if (Status == STATUS_SUCCESS) {
        Unit->State = YdUnitRemoving;
    }
    Unit->EjectPending = FALSE;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    YdComplete(Reply, Status);
    if (Job->Srb != NULL) {
        YdSrbComplete(Adapter, Job->Srb, Status);
    }

    if (Status == STATUS_SUCCESS) {
        YdUnitStopMedia(Unit, TRUE, STATUS_SUCCESS);
    }
}

/* ------------------------------------------------------------------ */
/* UnitWatch                                                            */
/* ------------------------------------------------------------------ */

NTSTATUS
YdUnitWatchSubmit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ YD_COMPLETION Completion)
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

    if (unit->Watch.Routine != NULL) {
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }

    if ((unit->State != YdUnitPreparing) &&
        (unit->State != YdUnitReady)) {
        /* Match a late Watch to the same result as an already armed one. */
        status = unit->PrepareFailure;
        KeReleaseSpinLock(&unit->Lock, oldIrql);
        return status;
    }

    unit->Watch = Completion;
    KeReleaseSpinLock(&unit->Lock, oldIrql);
    return STATUS_PENDING;
}
