/*++
    media/media.c - 介质视图与每盘 PASSIVE 媒体 worker。

    契约（2026-12-07-driver-protocol-contract.md §10.1 / §10.2）：
      - 视图映射（MmMapViewInSystemSpace）与解除映射（MmUnmapViewInSystemSpace）
        只在 PASSIVE；建盘作业与拆除作业都在控制器线程（PASSIVE）上跑；
      - 每次介质访问：IoAllocateMdl + MmProbeAndLockPages（PASSIVE），
        MmGetSystemAddressForMdlSafe 之后在锁外做拷贝；
      - 自旋锁内不做批量拷贝：TargetLock 只做准入、摘队和计数；
      - 视图归本模块所有：建盘时由状态表在锁内登记，worker 退出前自己解映射。

    媒体面是唯一写 Target->Media.* 的地方：状态 Running/Stopping/Stopped、
    Pending、队列与视图；worker 线程退出后只报告 YD_EVT_MEDIA_TERMINATED，
    拆不拆由控制器决定。关闭是"发命令"：YdMediaBeginClose 只置 Stopping、
    记录 CloseStatus、唤醒 worker，立即返回；不 join、不轮询。
--*/

#include "../core/defs.h"

static VOID YdMediaWorkerRoutine(_In_ PVOID Context);

NTSTATUS
YdMediaMapView(
    _Inout_ YD_TARGET *Target,
    _In_ PVOID Section,
    _In_ ULONG64 Size,
    _Out_ YD_VIEW *View)
{
    PVOID base = NULL;
    SIZE_T viewSize = (SIZE_T)Size;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Target);

    View->Base = 0;
    View->Size = 0;

    if (Section == NULL || Size == 0) {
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
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_VIEW *View)
{
    UNREFERENCED_PARAMETER(Target);

    if (View->Base != 0) {
        MmUnmapViewInSystemSpace((PVOID)(ULONG_PTR)View->Base);
        View->Base = 0;
        View->Size = 0;
    }
}

/* 锁内：建盘提交时把映射好的视图登记到媒体模块。 */
VOID
YdMediaSetViewLocked(
    _Inout_ YD_TARGET *Target,
    _In_ ULONG64 Base,
    _In_ ULONG64 Size)
{
    Target->Media.View.Base = Base;
    Target->Media.View.Size = Size;
}

NTSTATUS
YdMediaStartWorker(
    _Inout_ YD_TARGET *Target)
{
    HANDLE handle = NULL;
    NTSTATUS status;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    if (Target->Media.WorkerReady || Target->Media.WorkerLive) {
        /* 已经在跑（或正在退出的上一代）：拒绝，且不重初始化事件。 */
        KeReleaseSpinLock(&Target->Lock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    KeInitializeEvent(&Target->Media.Wake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Target->Media.Exit, NotificationEvent, FALSE);

    status = PsCreateSystemThread(&handle,
                                  THREAD_ALL_ACCESS,
                                  NULL,
                                  NULL,
                                  NULL,
                                  YdMediaWorkerRoutine,
                                  Target);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ZwClose(handle);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    Target->Media.WorkerLive = TRUE;
    Target->Media.WorkerReady = TRUE;
    /* 线程从这里开始是一条完整的 worker 生命周期；建盘提交随后会再置一次
       Running（状态表在锁内调 ResetLocked），这里先让状态自洽。 */
    Target->Media.State = YdMediaRunning;
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    return STATUS_SUCCESS;
}

/* 适配器初始化：对象构造后调用一次，此时还没有并发。 */
VOID
YdMediaInit(
    _Inout_ YD_TARGET *Target)
{
    KeInitializeEvent(&Target->Media.Wake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Target->Media.Exit, NotificationEvent, FALSE);
    Target->Media.WorkerLive = FALSE;
    Target->Media.WorkerReady = FALSE;
    Target->Media.CloseStatus = STATUS_SUCCESS;
    Target->Media.View.Base = 0;
    Target->Media.View.Size = 0;
    YdMediaResetLocked(Target);
}

/* 锁内：为一盘新介质复位媒体面私有状态。由状态表在提交建盘时调用。
   视图由 YdMediaSetViewLocked 紧接着登记；worker 线程只在被唤醒后看状态。 */
VOID
YdMediaResetLocked(
    _Inout_ YD_TARGET *Target)
{
    InitializeListHead(&Target->Media.Queue);
    Target->Media.Pending = 0;
    Target->Media.State = YdMediaRunning;
    Target->Media.CloseStatus = STATUS_SUCCESS;
}

/* 停止收尾：把队列里剩下的请求按 CloseStatus 完成、解映射视图、置 Stopped。
   返回是否需要报告 MEDIA_TERMINATED；报告由调用方在"线程即将退出"的位置做，
   保证 StartWorker 看到 WorkerLive == FALSE 时旧线程已不再碰事件与 target。
   只在 PASSIVE 调用（worker 自己，或没有 worker 时的控制器/卸载线程）。 */
static
BOOLEAN
YdMediaFinishStop(
    _Inout_ YD_TARGET *Target)
{
    LIST_ENTRY done;
    YD_VIEW view;
    NTSTATUS closeStatus;
    BOOLEAN report = FALSE;
    KIRQL oldIrql;
    PLIST_ENTRY entry;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if (Target->Media.State == YdMediaStopped) {
        KeReleaseSpinLock(&Target->Lock, oldIrql);
        return FALSE;
    }

    closeStatus = Target->Media.CloseStatus;

    while (!IsListEmpty(&Target->Media.Queue)) {
        entry = RemoveHeadList(&Target->Media.Queue);
        if (Target->Media.Pending > 0) {
            Target->Media.Pending--;
        }
        InsertTailList(&done, entry);
    }

    view = Target->Media.View;
    Target->Media.View.Base = 0;
    Target->Media.View.Size = 0;

    Target->Media.State = YdMediaStopped;
    Target->Media.WorkerReady = FALSE;
    report = (Target->Media.Pending == 0) &&
             (Target->Lifecycle == YdLifecycleRemoving);

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (view.Base != 0) {
        YdMediaUnmapView(Target, &view);
    }

    while (!IsListEmpty(&done)) {
        YD_MEDIA_REQUEST *request;

        entry = RemoveHeadList(&done);
        request = CONTAINING_RECORD(entry, YD_MEDIA_REQUEST, Link);
        YdSrbComplete(Target->Adapter, request->Srb, closeStatus);
        YdFree(request);
    }

    YdStateSignalProgress(Target);

    return report;
}

/* 关闭媒体面：只发命令，不 join、不轮询。worker 自己退出、自己解映射、
   自己报 MEDIA_TERMINATED。没有 worker 时在这里就地收尾（PASSIVE）。 */
VOID
YdMediaBeginClose(
    _Inout_ YD_TARGET *Target,
    _In_ NTSTATUS CloseStatus)
{
    KIRQL oldIrql;
    BOOLEAN wake = FALSE;
    BOOLEAN inlineStop = FALSE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if (Target->Media.State == YdMediaRunning) {
        Target->Media.State = YdMediaStopping;
        Target->Media.CloseStatus = CloseStatus;
        Target->Media.WorkerReady = FALSE;

        if (Target->Media.WorkerLive) {
            wake = TRUE;
        } else {
            inlineStop = TRUE;
        }
    } else if (Target->Media.State == YdMediaStopping) {
        wake = Target->Media.WorkerLive;
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (wake) {
        KeSetEvent(&Target->Media.Wake, IO_NO_INCREMENT, FALSE);
    }

    if (inlineStop) {
        if (YdMediaFinishStop(Target)) {
            YdControllerNotify(Target->Adapter, Target->Index, YD_EVT_MEDIA_TERMINATED);
        }
    }
}

/* adapter 卸载专用：BeginClose + 等自己的 worker 退出（只等自己创建的对象）。 */
VOID
YdMediaStop(
    _Inout_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    BOOLEAN live;

    YdMediaBeginClose(Target, STATUS_CANCELLED);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    live = Target->Media.WorkerLive;
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (live) {
        YD_TRACE_ARG("MSTOP:wait", Target->Index);
        KeWaitForSingleObject(&Target->Media.Exit, Executive, KernelMode, FALSE, NULL);
        YD_TRACE_ARG("MSTOP:joined", Target->Index);
    }
}

/* 直通入口：准入 + 入队，一个临界区，DISPATCH 安全。 */
BOOLEAN
YdMediaTryServe(
    _Inout_ YD_TARGET *Target,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG64 Offset,
    _In_ ULONG Length,
    _In_ BOOLEAN IsWrite)
{
    YD_MEDIA_REQUEST *request;
    KIRQL oldIrql;
    BOOLEAN accepted = FALSE;
    ULONG64 seq = 0;

    request = (YD_MEDIA_REQUEST *)YdAlloc(sizeof(YD_MEDIA_REQUEST), YD_TAG_MEDIA);
    if (request == NULL) {
        return FALSE;
    }

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    if ((Target->Lifecycle == YdLifecycleReady) &&
        Target->Configured &&
        (Target->Media.State == YdMediaRunning) &&
        (Target->Media.View.Base != 0) &&
        Target->Media.WorkerReady &&
        !Target->ResetPaused &&
        (Length != 0) &&
        (Length <= YD_MAX_TRANSFER) &&
        (Offset <= Target->Media.View.Size) &&
        ((ULONG64)Length <= Target->Media.View.Size - Offset)) {

        if (IsWrite) {
            if (!Target->ReadOnly && !Target->EjectPending) {
                accepted = TRUE;
            }
        } else {
            accepted = TRUE;
        }
    }

    if (accepted) {
        seq = (ULONG64)InterlockedIncrement64((volatile LONG64 *)&Target->Adapter->NextEventId);
        RtlZeroMemory(request, sizeof(*request));
        request->Srb = Srb;
        request->DirectSeq = seq;
        request->Offset = Offset;
        request->Length = Length;
        request->IsWrite = IsWrite;
        request->Started = FALSE;
        request->Aborted = FALSE;

        Target->Media.Pending++;
        InsertTailList(&Target->Media.Queue, &request->Link);
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if (!accepted) {
        YdFree(request);
        return FALSE;
    }

    YD_TRACE_ARG2("MD:serve", Length, IsWrite);

    KeSetEvent(&Target->Media.Wake, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

/* reset / abort：只摘 Started == FALSE 的媒体请求，锁外按取消完成。 */
VOID
YdMediaCancelUnstarted(
    _Inout_ YD_TARGET *Target)
{
    LIST_ENTRY done;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    InitializeListHead(&done);

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    entry = Target->Media.Queue.Flink;
    while (entry != &Target->Media.Queue) {
        YD_MEDIA_REQUEST *request = CONTAINING_RECORD(entry, YD_MEDIA_REQUEST, Link);
        PLIST_ENTRY next = entry->Flink;

        if (!request->Started) {
            RemoveEntryList(&request->Link);
            request->Aborted = TRUE;
            if (Target->Media.Pending > 0) {
                Target->Media.Pending--;
            }
            InsertTailList(&done, &request->Link);
        }
        entry = next;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    while (!IsListEmpty(&done)) {
        entry = RemoveHeadList(&done);
        {
            YD_MEDIA_REQUEST *request = CONTAINING_RECORD(entry, YD_MEDIA_REQUEST, Link);
            YdSrbComplete(Target->Adapter, request->Srb, STATUS_CANCELLED);
            YdFree(request);
        }
    }

    YdStateSignalProgress(Target);
}

/* 锁外拷贝是否落地（flush / reset 的屏障谓词）。 */
BOOLEAN
YdMediaIdle(
    _In_ YD_TARGET *Target)
{
    KIRQL oldIrql;
    BOOLEAN idle;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    idle = (Target->Media.Pending == 0);
    KeReleaseSpinLock(&Target->Lock, oldIrql);
    return idle;
}

/* flush 水位谓词：水位之前的媒体写请求由媒体面自己回答。 */
BOOLEAN
YdMediaFlushDrained(
    _In_ YD_TARGET *Target,
    _In_ ULONG64 Watermark)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    BOOLEAN drained = TRUE;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);

    for (entry = Target->Media.Queue.Flink;
         entry != &Target->Media.Queue;
         entry = entry->Flink) {

        YD_MEDIA_REQUEST *request = CONTAINING_RECORD(entry, YD_MEDIA_REQUEST, Link);

        if (request->IsWrite && (request->DirectSeq <= Watermark)) {
            drained = FALSE;
            break;
        }
    }

    KeReleaseSpinLock(&Target->Lock, oldIrql);
    return drained;
}

/* ------------------------------------------------------------------ */
/* worker                                                              */
/* ------------------------------------------------------------------ */

static
VOID
YdMediaExecute(
    _Inout_ YD_TARGET *Target,
    _Inout_ YD_MEDIA_REQUEST *Request)
{
    NTSTATUS status = STATUS_SUCCESS;
    PMDL mdl = NULL;
    PVOID systemVa;
    BOOLEAN locked = FALSE;
    ULONG64 base;
    ULONG64 size;
    KIRQL oldIrql;

    KeAcquireSpinLock(&Target->Lock, &oldIrql);
    base = Target->Media.View.Base;
    size = Target->Media.View.Size;
    if (Request->Aborted || Target->ResetPaused || (base == 0)) {
        status = STATUS_CANCELLED;
    }
    KeReleaseSpinLock(&Target->Lock, oldIrql);

    if ((status == STATUS_SUCCESS) &&
        ((Request->Offset > size) || ((ULONG64)Request->Length > size - Request->Offset))) {
        status = STATUS_INVALID_PARAMETER;
    }

    if (status == STATUS_SUCCESS) {
        mdl = IoAllocateMdl((PVOID)(ULONG_PTR)(base + Request->Offset),
                            Request->Length,
                            FALSE,
                            FALSE,
                            NULL);
        if (mdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (status == STATUS_SUCCESS) {
        __try {
            MmProbeAndLockPages(mdl,
                                KernelMode,
                                Request->IsWrite ? IoModifyAccess : IoReadAccess);
            locked = TRUE;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            locked = FALSE;
        }

        if (!locked) {
            IoFreeMdl(mdl);
            mdl = NULL;
            status = STATUS_IO_DEVICE_ERROR;
        }
    }

    if (locked) {
        systemVa = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
        if (systemVa == NULL) {
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
            status = STATUS_IO_DEVICE_ERROR;
        } else {
            if (Request->IsWrite) {
                RtlCopyMemory(systemVa, Request->Srb->DataBuffer, Request->Length);
            } else {
                RtlCopyMemory(Request->Srb->DataBuffer, systemVa, Request->Length);
            }
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
        }
    }

    YdSrbComplete(Target->Adapter, Request->Srb, status);
}

static
VOID
YdMediaWorkerRoutine(
    _In_ PVOID Context)
{
    YD_TARGET *target = (YD_TARGET *)Context;

    for (;;) {
        KIRQL oldIrql;
        BOOLEAN stopping;

        KeWaitForSingleObject(&target->Media.Wake, Executive, KernelMode, FALSE, NULL);

        for (;;) {
            YD_MEDIA_REQUEST *request = NULL;

            KeAcquireSpinLock(&target->Lock, &oldIrql);
            if (target->Media.State != YdMediaRunning) {
                KeReleaseSpinLock(&target->Lock, oldIrql);
                break;
            }
            if (!IsListEmpty(&target->Media.Queue)) {
                PLIST_ENTRY entry = target->Media.Queue.Flink;
                YD_MEDIA_REQUEST *head = CONTAINING_RECORD(entry, YD_MEDIA_REQUEST, Link);

                /* 队头只标记 Started、不摘下：flush 的水位检查能看到正在拷贝的这一笔。 */
                if (!head->Started) {
                    head->Started = TRUE;
                    request = head;
                }
            }
            KeReleaseSpinLock(&target->Lock, oldIrql);

            if (request == NULL) {
                break;
            }

            YdMediaExecute(target, request);

            KeAcquireSpinLock(&target->Lock, &oldIrql);
            RemoveEntryList(&request->Link);
            if (target->Media.Pending > 0) {
                target->Media.Pending--;
            }
            /* 每完成一笔：在锁内重算聚合信号（mainline §13.1 第 2 条）。 */
            YdStateSignalProgressLocked(target);
            KeReleaseSpinLock(&target->Lock, oldIrql);

            YdFree(request);
        }

        KeAcquireSpinLock(&target->Lock, &oldIrql);
        stopping = (target->Media.State != YdMediaRunning);
        KeReleaseSpinLock(&target->Lock, oldIrql);

        if (stopping) {
            break;
        }
    }

    YD_TRACE_ARG("MW:exit", target->Index);

    /* 自己清活、自己解映射、自己报位。顺序保证：
       1. FinishStop 只清队列/视图/状态；
       2. 置 Exit（adapter 卸载的等待点）；
       3. 清 WorkerLive —— 此后新的 StartWorker 才能安全重初始化事件；
       4. 报 MEDIA_TERMINATED，控制器才会让排队中的 Create 执行。 */
    {
        BOOLEAN report = YdMediaFinishStop(target);
        KIRQL oldIrql;

        KeSetEvent(&target->Media.Exit, IO_NO_INCREMENT, FALSE);

        KeAcquireSpinLock(&target->Lock, &oldIrql);
        target->Media.WorkerLive = FALSE;
        KeReleaseSpinLock(&target->Lock, oldIrql);

        if (report) {
            YdControllerNotify(target->Adapter, target->Index, YD_EVT_MEDIA_TERMINATED);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}
