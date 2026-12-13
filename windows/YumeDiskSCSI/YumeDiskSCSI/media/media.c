/*++
    media/media.c - 页路径的 section 视图与页单元 PASSIVE worker。

    契约：
      - page worker 只属于页路径单元：ConfigureUnit 选定 Page 时创建，槽路径
        单元不建线程；创建失败让本次 ConfigureUnit 失败并回滚视图；
      - ConfigureUnit 在 PASSIVE 上只 MmMapViewInSystemSpace，校验视图大小
        不小于 DiskSizeBytes；不预锁定、不建段数组，页路径不按磁盘容量设上限；
      - StartIo 页路径只做准入（Ready/Page、范围、只读/弹出）和入队，
        页写时 PageWrites++，然后唤醒 worker；SRB 由 worker 异步完成；
      - worker 对每笔请求 IoAllocateMdl(view.Base + offset, length) +
        MmProbeAndLockPages（读 IoReadAccess、写 IoModifyAccess），
        MmGetSystemAddressForMdlSafe 后在锁外 RtlCopyMemory，再解锁、释放 MDL；
      - 拆除先置 Removing、标记队列 Aborted、唤醒 worker、等 worker 退出，
        之后才解映射视图；队列中未执行请求以 CANCELLED 完成。
--*/

#include "../core/defs.h"

static VOID YdPageThreadRoutine(_In_ PVOID Context);

NTSTATUS
YdMediaMapView(
    _Inout_ YD_UNIT *Unit,
    _In_ PVOID Section,
    _In_ ULONG64 Size,
    _Out_ YD_VIEW *View)
{
    PVOID base = NULL;
    SIZE_T viewSize = (SIZE_T)Size;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Unit);

    RtlZeroMemory(View, sizeof(*View));

    if ((Section == NULL) || (Size == 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    __try {
        status = MmMapViewInSystemSpace(Section, &base, &viewSize);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
        base = NULL;
    }

    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 视图必须覆盖整个磁盘；不足时解映射并失败。 */
    if ((ULONG64)viewSize < Size) {
        MmUnmapViewInSystemSpace(base);
        return STATUS_INVALID_PARAMETER;
    }

    View->Base = (ULONG64)(ULONG_PTR)base;
    View->Size = (ULONG64)viewSize;
    return STATUS_SUCCESS;
}

VOID
YdMediaUnmapView(
    _Inout_ YD_VIEW *View)
{
    if (View->Base != 0) {
        MmUnmapViewInSystemSpace((PVOID)(ULONG_PTR)View->Base);
        View->Base = 0;
    }

    View->Size = 0;
}

/* ------------------------------------------------------------------ */
/* page worker 生命周期                                                 */
/* ------------------------------------------------------------------ */

/* 页路径单元创建 worker。只由 ConfigureUnit（PASSIVE）在映射视图之后调用；
   失败时不留下任何线程状态，调用方回滚视图并让建盘失败。 */
NTSTATUS
YdPageStart(
    _Inout_ YD_UNIT *Unit)
{
    HANDLE handle = NULL;
    NTSTATUS status;

    Unit->PageStop = 0;
    Unit->PageAborted = 0;
    Unit->PageStarted = 0;
    Unit->PageWrites = 0;
    InitializeListHead(&Unit->PageList);
    KeInitializeEvent(&Unit->PageWake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Unit->PageExited, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdPageThreadRoutine,
                                  Unit);
    if (NT_SUCCESS(status)) {
        InterlockedExchange(&Unit->PageStarted, 1);
        ZwClose(handle);
    }

    return status;
}

/* 拆除：标记队列 Aborted，唤醒 worker 取消未执行请求，并等它退出。
   从未启动的槽路径单元直接返回；退出后清 PageStarted，重复调用无副作用。
   worker 退出后不再访问视图/单元，调用方可以解映射。PASSIVE。 */
VOID
YdPageStop(
    _Inout_ YD_UNIT *Unit)
{
    if (Unit->PageStarted == 0) {
        return;
    }

    InterlockedExchange(&Unit->PageStop, 1);
    InterlockedExchange(&Unit->PageAborted, 1);
    KeSetEvent(&Unit->PageWake, IO_NO_INCREMENT, FALSE);

    KeWaitForSingleObject(&Unit->PageExited,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);
    InterlockedExchange(&Unit->PageStarted, 0);
}

/* ------------------------------------------------------------------ */
/* 提交                                                                */
/* ------------------------------------------------------------------ */

/* StartIo 页路径：锁内准入并入队。返回 STATUS_PENDING 表示 SRB 所有权已经
   交给 worker；其余返回值表示未入队，调用方立即完成。 */
NTSTATUS
YdPageSubmit(
    _Inout_ YD_UNIT *Unit,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite)
{
    YD_PAGE_JOB *job;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN accepted = FALSE;

    if ((Length == 0) || (Srb->DataBuffer == NULL)) {
        return STATUS_INVALID_PARAMETER;
    }

    job = (YD_PAGE_JOB *)YdAlloc(sizeof(YD_PAGE_JOB), YD_TAG_JOB);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Srb = Srb;
    job->Offset = Offset;
    job->Length = Length;
    job->IsWrite = IsWrite;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);

    if ((Unit->State != YdUnitReady) || (Unit->Mode != YdPathPage)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (IsWrite && Unit->ReadOnly) {
        status = STATUS_MEDIA_WRITE_PROTECTED;
    } else if (IsWrite && Unit->EjectPending) {
        /* 安全弹出期间的新写：ABORTED COMMAND，不回退槽路径。 */
        status = STATUS_DEVICE_BUSY;
    } else if ((Unit->View.Base == 0) ||
               (Offset > Unit->DiskSizeBytes) ||
               ((ULONG64)Length > Unit->DiskSizeBytes - Offset)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if ((Unit->PageAborted != 0) ||
               !ExAcquireRundownProtection(&Unit->Rundown)) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        accepted = TRUE;
        if (IsWrite) {
            /* 只有页写进入 flush 谓词；页读不阻塞 flush。 */
            Unit->PageWrites++;
        }
        InsertTailList(&Unit->PageList, &job->Link);
    }

    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if (!accepted) {
        YdFree(job);
        return status;
    }

    KeSetEvent(&Unit->PageWake, IO_NO_INCREMENT, FALSE);
    return STATUS_PENDING;
}

/* ------------------------------------------------------------------ */
/* worker                                                              */
/* ------------------------------------------------------------------ */

/* 每笔请求在 PASSIVE 上重新建 MDL 并锁页；拷贝在锁外完成。 */
static
NTSTATUS
YdPageExecute(
    _Inout_ YD_UNIT *Unit,
    _In_ const YD_PAGE_JOB *Job)
{
    ULONG64 base;
    ULONG64 size;
    PMDL mdl;
    PVOID systemVa;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN locked = FALSE;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Unit->Lock, &oldIrql);
    base = Unit->View.Base;
    size = Unit->View.Size;
    KeReleaseSpinLock(&Unit->Lock, oldIrql);

    if ((base == 0) ||
        (Job->Offset > size) ||
        ((ULONG64)Job->Length > size - Job->Offset)) {
        return STATUS_DEVICE_NOT_READY;
    }

    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)(base + Job->Offset),
                        Job->Length,
                        FALSE,
                        FALSE,
                        NULL);
    if (mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try {
        MmProbeAndLockPages(mdl,
                            KernelMode,
                            Job->IsWrite ? IoModifyAccess : IoReadAccess);
        locked = TRUE;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        locked = FALSE;
    }

    if (!locked) {
        IoFreeMdl(mdl);
        return STATUS_IO_DEVICE_ERROR;
    }

    systemVa = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
    if (systemVa == NULL) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try {
        if (Job->IsWrite) {
            RtlCopyMemory(systemVa, Job->Srb->DataBuffer, Job->Length);
        } else {
            RtlCopyMemory(Job->Srb->DataBuffer, systemVa, Job->Length);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_IO_DEVICE_ERROR;
    }

    MmUnlockPages(mdl);
    IoFreeMdl(mdl);

    return status;
}

/* 完成一笔页请求：页写计数、rundown、进度、SRB 都在锁外收尾。 */
static
VOID
YdPageFinish(
    _Inout_ YD_UNIT *Unit,
    _Inout_ YD_PAGE_JOB *Job,
    _In_ NTSTATUS Status)
{
    PSTORAGE_REQUEST_BLOCK srb = Job->Srb;
    BOOLEAN isWrite = Job->IsWrite;
    KIRQL oldIrql;

    YdFree(Job);

    if (isWrite) {
        KeAcquireSpinLock(&Unit->Lock, &oldIrql);
        if (Unit->PageWrites > 0) {
            Unit->PageWrites--;
        }
        KeReleaseSpinLock(&Unit->Lock, oldIrql);
    }

    ExReleaseRundownProtection(&Unit->Rundown);
    YdUnitSignalProgress(Unit);
    YdSrbComplete(Unit->Adapter, srb, Status);
}

static
VOID
YdPageThreadRoutine(
    _In_ PVOID Context)
{
    YD_UNIT *unit = (YD_UNIT *)Context;

    for (;;) {
        KeWaitForSingleObject(&unit->PageWake,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);

        for (;;) {
            YD_PAGE_JOB *job = NULL;
            BOOLEAN aborted;
            KIRQL oldIrql;

            KeAcquireSpinLock(&unit->Lock, &oldIrql);
            if (!IsListEmpty(&unit->PageList)) {
                PLIST_ENTRY entry = RemoveHeadList(&unit->PageList);
                job = CONTAINING_RECORD(entry, YD_PAGE_JOB, Link);
            }
            aborted = (unit->PageAborted != 0);
            KeReleaseSpinLock(&unit->Lock, oldIrql);

            if (job == NULL) {
                break;
            }

            if (aborted) {
                YdPageFinish(unit, job, STATUS_CANCELLED);
            } else {
                YdPageFinish(unit, job, YdPageExecute(unit, job));
            }
        }

        if ((unit->PageStop != 0) || (unit->PageAborted != 0)) {
            break;
        }
    }

    /* 终止前把残留请求按取消完成：提交与 abort 交错时不会再有人处理它们。 */
    for (;;) {
        YD_PAGE_JOB *job = NULL;
        KIRQL oldIrql;

        KeAcquireSpinLock(&unit->Lock, &oldIrql);
        if (!IsListEmpty(&unit->PageList)) {
            PLIST_ENTRY entry = RemoveHeadList(&unit->PageList);
            job = CONTAINING_RECORD(entry, YD_PAGE_JOB, Link);
        }
        KeReleaseSpinLock(&unit->Lock, oldIrql);

        if (job == NULL) {
            break;
        }
        YdPageFinish(unit, job, STATUS_CANCELLED);
    }

    /* 置 PageExited 之后不再访问 unit/视图；拆除路径等这个事件后才解映射。 */
    KeSetEvent(&unit->PageExited, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}
