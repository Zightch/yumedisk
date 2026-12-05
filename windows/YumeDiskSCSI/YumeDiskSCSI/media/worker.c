#include "media.h"

#include "..\\core\\memory.h"
#include "..\\core\\protocol.h"

/* ZwWaitForSingleObject 只在 ntifs.h 里声明；这里只用到这一条，不把整个
   ntifs.h 拉进 miniport 的包含链。原型与 WDK 10.0.28000.0 的声明一致。 */
NTSYSAPI
NTSTATUS
NTAPI
ZwWaitForSingleObject(
    _In_ HANDLE Handle,
    _In_ BOOLEAN Alertable,
    _In_opt_ PLARGE_INTEGER Timeout
    );

/* A direct media SRB cannot use a pageable section from HwStartIo: touching a
   pageable page there would fault at DISPATCH_LEVEL. Every mapped media view,
   file or memory, therefore stays pageable and every direct SRB is copied by
   the target's own PASSIVE_LEVEL worker. A disk waiting for a cold page only
   stalls its own queue. */

static
BOOLEAN
DiskMediaWorkerReady(
    _In_ const PYUME_DISK Disk
)
{
    return InterlockedCompareExchange(
        &Disk->Media.State,
        0,
        0) == YUME_MEDIA_WORKER_READY;
}

static
BOOLEAN
DiskMediaWorkerStopping(
    _In_ const PYUME_DISK Disk
)
{
    return InterlockedCompareExchange(
        &Disk->Media.Stop,
        0,
        0) != 0;
}

static
VOID
DiskMediaCompleteRequest(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_MEDIA_REQUEST Request,
    _In_ NTSTATUS Status,
    _In_ ULONG Completed
)
{
    PYUME_DISK disk;

    disk = &Extension->Disk[Request->TargetId];
    ExReleaseRundownProtection(&disk->MediaRundown);
    DiskCompleteScsiSrb(Extension, Request->Srb, Status, Completed);
    DiskFree(Request);
}

/* 一次直接媒体访问拆成两段，给 reset 一个可同步的边界：
   1. DiskPrepareMediaStaging 在 worker 的 PASSIVE 上下文锁页，并用
      MmGetSystemAddressForMdlSafe 取得该范围在系统空间中的非分页映射；
   2. worker 在 Media.CopyLock 内用这个系统映射做一次已锁页的拷贝。
   reset 先把已 Started 的请求标成 Aborted（停止标志），再取一次 CopyLock：
   第 1 段还没结束的请求在闸门内看到 Aborted，跳过拷贝；已经在拷贝的请求
   由 reset 等它退出 CopyLock 后才返回，介质不会在 reset 之后再被改写。 */
typedef struct _YUME_MEDIA_STAGING {
    PMDL Mdl;
    /* MDL 的系统映射，不是原 section 视图地址：锁页后原视图仍可能是可分页
       地址，DISPATCH_LEVEL 下不能直接访问。 */
    PUCHAR MediaVa;
    PUCHAR DataVa;
    ULONG Length;
    BOOLEAN Write;
} YUME_MEDIA_STAGING, *PYUME_MEDIA_STAGING;

static
YUME_MEDIA_RESULT
DiskPrepareMediaStaging(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _Inout_updates_bytes_(DataLength) PUCHAR DataBuffer,
    _In_ BOOLEAN Write,
    _Out_ PYUME_MEDIA_STAGING Staging
)
{
    PUCHAR mediaBase;
    UINT64 mediaSize;
    UINT64 offset;
    UINT64 sectorSize;
    KIRQL oldIrql;
    PMDL mdl;
    BOOLEAN locked;

    RtlZeroMemory(Staging, sizeof(*Staging));
    Staging->DataVa = DataBuffer;
    Staging->Write = Write;

    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = (PUCHAR)Disk->MediaBase;
    mediaSize = Disk->MediaSize;
    sectorSize = Disk->SectorSize;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    if (mediaBase == NULL) {
        return YumeMediaNotMapped;
    }

    if (DataLength == 0u) {
        return YumeMediaServed;
    }

    if (sectorSize == 0u || Lba > (MAXULONGLONG / sectorSize)) {
        return YumeMediaOutOfRange;
    }

    offset = Lba * sectorSize;
    if (offset > mediaSize || (UINT64)DataLength > (mediaSize - offset)) {
        return YumeMediaOutOfRange;
    }

    mdl = IoAllocateMdl(mediaBase + offset, DataLength, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return YumeMediaFaulted;
    }

    /* MmProbeAndLockPages 在缺页失败时抛出异常；锁失败时 MDL 由调用方直接
       释放，不能再调 MmUnlockPages。 */
    locked = FALSE;
    __try {
        MmProbeAndLockPages(
            mdl,
            KernelMode,
            Write ? IoModifyAccess : IoReadAccess);
        locked = TRUE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        locked = FALSE;
    }

    if (!locked) {
        IoFreeMdl(mdl);
        return YumeMediaFaulted;
    }

    Staging->Mdl = NULL;
    /* 页锁定只保证内容不会被换出，不保证原 section 视图的虚拟地址在
       DISPATCH_LEVEL 可用。这里仍在 worker 的 PASSIVE 上下文，先用
       MmGetSystemAddressForMdlSafe 建好 MDL 的非分页系统映射；随后
       CopyLock 内只用这个地址拷贝，自旋锁内不调用只能在 PASSIVE 的 API。
       映射失败按介质故障收敛到当前 SRB；MDL 在这里就地释放，Staging->Mdl
       保持 NULL，调用方的统一释放路径不会二次释放。 */
    Staging->MediaVa = (PUCHAR)MmGetSystemAddressForMdlSafe(
        mdl,
        NormalPagePriority);
    if (Staging->MediaVa == NULL) {
        MmUnlockPages(mdl);
        IoFreeMdl(mdl);
        return YumeMediaFaulted;
    }

    Staging->Mdl = mdl;
    Staging->Length = DataLength;
    return YumeMediaServed;
}

/* 调用者持有 Media.CopyLock（DISPATCH_LEVEL）。页已锁，MediaVa 是
   MmGetSystemAddressForMdlSafe 建好的系统映射，读写都不会缺页；自旋锁内不做
   任何可能阻塞的调用。 */
static
VOID
DiskCopyMediaStagingLocked(
    _In_ PYUME_MEDIA_STAGING Staging
)
{
    if (Staging->Length == 0u) {
        return;
    }

    if (Staging->Write) {
        RtlCopyMemory(
            Staging->MediaVa,
            Staging->DataVa,
            (SIZE_T)Staging->Length);
    } else {
        RtlCopyMemory(
            Staging->DataVa,
            Staging->MediaVa,
            (SIZE_T)Staging->Length);
    }
}

static
VOID
DiskReleaseMediaStaging(
    _Inout_ PYUME_MEDIA_STAGING Staging
)
{
    if (Staging->Mdl != NULL) {
        MmUnlockPages(Staging->Mdl);
        IoFreeMdl(Staging->Mdl);
        Staging->Mdl = NULL;
    }
}

static
VOID
DiskDrainMediaQueue(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_DISK Disk,
    _In_ NTSTATUS Status
)
{
    for (;;) {
        KIRQL oldIrql;
        PLIST_ENTRY entry;
        PYUME_MEDIA_REQUEST request;

        KeAcquireSpinLock(&Disk->Media.QueueLock, &oldIrql);
        if (IsListEmpty(&Disk->Media.Queue)) {
            KeReleaseSpinLock(&Disk->Media.QueueLock, oldIrql);
            break;
        }
        entry = RemoveHeadList(&Disk->Media.Queue);
        request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
        if (request->Write) {
            DiskSignalFlushProgress(Extension);
        }
        KeReleaseSpinLock(&Disk->Media.QueueLock, oldIrql);

        DiskMediaCompleteRequest(Extension, request, Status, 0u);
    }
}

static
VOID
DiskMediaWorkerThread(
    _In_ PVOID Context
)
{
    PYUME_DISK_MEDIA_WORKER worker;
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    BOOLEAN stopping;

    worker = (PYUME_DISK_MEDIA_WORKER)Context;
    extension = (PDEVICE_CONTEXT)worker->DeviceExtension;
    disk = &extension->Disk[worker->TargetId];
    stopping = FALSE;

    for (;;) {
        KeWaitForSingleObject(
            &worker->Event,
            Executive,
            KernelMode,
            FALSE,
            NULL);

        if (DiskMediaWorkerStopping(disk)) {
            break;
        }

        for (;;) {
            KIRQL oldIrql;
            PYUME_MEDIA_REQUEST request;
            YUME_MEDIA_RESULT result;
            NTSTATUS status;
            ULONG completed;

            request = NULL;
            KeAcquireSpinLock(&worker->QueueLock, &oldIrql);
            if (!IsListEmpty(&worker->Queue)) {
                request = CONTAINING_RECORD(
                    worker->Queue.Flink,
                    YUME_MEDIA_REQUEST,
                    Link);
                request->Started = TRUE;
            } else {
                /* 队列清空后先重置事件。停止路径的 SetEvent 可能紧跟在这次
                   重置之后，所以重置后、进入等待之前必须再查一次停止标志，
                   否则这次唤醒会被吃掉，线程永远等下去。 */
                KeResetEvent(&worker->Event);
                if (DiskMediaWorkerStopping(disk)) {
                    stopping = TRUE;
                }
            }
            KeReleaseSpinLock(&worker->QueueLock, oldIrql);

            if (stopping) {
                break;
            }
            if (request == NULL) {
                break;
            }

            status = STATUS_DEVICE_NOT_CONNECTED;
            completed = 0u;
            if (DiskInstanceIsCurrent(disk, request->Instance) &&
                DiskIsPresent(disk) &&
                disk->Configured &&
                !DiskIsRemoving(disk)) {
                if (InterlockedCompareExchange(&request->Aborted, 0, 0) != 0) {
                    /* reset 已经标停：连调页都不做，直接取消。 */
                    status = STATUS_CANCELLED;
                } else {
                    YUME_MEDIA_STAGING staging;
                    KIRQL copyIrql;
                    BOOLEAN copied;

                    result = DiskPrepareMediaStaging(
                        disk,
                        request->Lba,
                        request->DataLength,
                        (PUCHAR)request->Srb->DataBuffer,
                        request->Write,
                        &staging);
                    copied = FALSE;
                    switch (result) {
                    case YumeMediaServed:
                        /* 拷贝闸门。reset 先置 Aborted 再取 CopyLock，所以这里
                           要么在 reset 返回前把拷贝做完，要么看到 Aborted 跳过：
                           不存在“reset 已返回、worker 随后才改介质”的窗口。 */
                        KeAcquireSpinLock(&worker->CopyLock, &copyIrql);
                        if (InterlockedCompareExchange(&request->Aborted, 0, 0) == 0) {
                            DiskCopyMediaStagingLocked(&staging);
                            copied = TRUE;
                        }
                        KeReleaseSpinLock(&worker->CopyLock, copyIrql);
                        if (copied) {
                            status = STATUS_SUCCESS;
                            completed = request->DataLength;
                        } else {
                            status = STATUS_CANCELLED;
                        }
                        break;
                    case YumeMediaOutOfRange:
                        status = STATUS_INVALID_PARAMETER;
                        break;
                    case YumeMediaFaulted:
                        status = STATUS_IO_DEVICE_ERROR;
                        break;
                    default:
                        status = STATUS_DEVICE_NOT_CONNECTED;
                        break;
                    }
                    DiskReleaseMediaStaging(&staging);
                }
            }

            KeAcquireSpinLock(&worker->QueueLock, &oldIrql);
            RemoveEntryList(&request->Link);
            /* 写请求离开媒体队列：等排空水位的一方据此醒来复查。 */
            if (request->Write) {
                DiskSignalFlushProgress(extension);
            }
            KeReleaseSpinLock(&worker->QueueLock, oldIrql);

            DiskMediaCompleteRequest(extension, request, status, completed);
        }

        if (stopping) {
            break;
        }
    }

    DiskDrainMediaQueue(extension, disk, STATUS_CANCELLED);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUME_MEDIA_REQUEST request;
    BOOLEAN hasMedia;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets ||
        DataLength > YUMEDISK_MEDIA_DIRECT_MAX_BYTES) {
        return FALSE;
    }

    disk = &extension->Disk[TargetId];
    if (!ExAcquireRundownProtection(&disk->MediaRundown)) {
        return FALSE;
    }

    KeAcquireSpinLock(&disk->BufferLock, &oldIrql);
    hasMedia = (disk->MediaBase != NULL);
    KeReleaseSpinLock(&disk->BufferLock, oldIrql);

    if (!hasMedia) {
        ExReleaseRundownProtection(&disk->MediaRundown);
        return FALSE;
    }

    /* 卸载已经开始：不再拉起 worker，这一笔退回批量路径，由 session close
       的队列结算完成。 */
    if (InterlockedCompareExchange(&disk->Media.Shutdown, 0, 0) != 0) {
        ExReleaseRundownProtection(&disk->MediaRundown);
        return FALSE;
    }

    if (!DiskMediaWorkerReady(disk)) {
        /* 第一次直写到达时补一次按需启动；worker 就绪前这一笔走批量路径。 */
        DiskStartMediaWorker(DeviceExtension, TargetId);
        ExReleaseRundownProtection(&disk->MediaRundown);
        return FALSE;
    }

    request = (PYUME_MEDIA_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        ExReleaseRundownProtection(&disk->MediaRundown);
        return FALSE;
    }

    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->Write = Write;
    request->Instance = DiskSnapshotInstance(disk);
    request->Lba = Lba;
    request->DataLength = DataLength;

    if (Write) {
        KIRQL mediaIrql;

        if (disk->ReadOnly) {
            DiskFree(request);
            ExReleaseRundownProtection(&disk->MediaRundown);
            return FALSE;
        }

        /* 写请求在这里同时取序号并插入本盘媒体队列，两步都在 WriteQueueLock
           内完成：flush/弹出在同一把锁下取水位，所以序号不大于水位的写在
           排空检查看到水位时一定已经可见。EjectPending 和 reset 的暂停计数
           也在同一把锁内复查，之后到达的写不会溜进正在进行的排空或 reset。
           锁顺序固定为 WriteQueueLock -> Media.QueueLock。 */
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        if (DiskIsEjectPending(disk) ||
            disk->DirectWritePause != 0 ||
            DiskIsRemoving(disk) ||
            !DiskIsPresent(disk) ||
            !disk->Configured) {
            KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
            DiskFree(request);
            ExReleaseRundownProtection(&disk->MediaRundown);
            return FALSE;
        }
        request->DirectSeq =
            (UINT64)InterlockedIncrement64(&extension->NextEventId);
        KeAcquireSpinLock(&disk->Media.QueueLock, &mediaIrql);
        InsertTailList(&disk->Media.Queue, &request->Link);
        KeReleaseSpinLock(&disk->Media.QueueLock, mediaIrql);
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    } else {
        KeAcquireSpinLock(&disk->Media.QueueLock, &oldIrql);
        InsertTailList(&disk->Media.Queue, &request->Link);
        KeReleaseSpinLock(&disk->Media.QueueLock, oldIrql);
    }

    KeSetEvent(&disk->Media.Event, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

static
BOOLEAN
DiskCreateMediaWorker(
    _Inout_ PYUME_DISK Disk
)
{
    NTSTATUS status;

    /* 上一次建线程失败可能留下 Stop=1；新线程从干净状态开始。停止路径在
       State 停在 CREATING 时等 work item 收尾，所以这里只有创建者在写。 */
    InterlockedExchange(&Disk->Media.Stop, 0);

    status = PsCreateSystemThread(
        &Disk->Media.ThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DiskMediaWorkerThread,
        &Disk->Media);
    if (!NT_SUCCESS(status)) {
        Disk->Media.ThreadHandle = NULL;
        return FALSE;
    }

    status = ObReferenceObjectByHandle(
        Disk->Media.ThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        KernelMode,
        &Disk->Media.ThreadObject,
        NULL);
    if (!NT_SUCCESS(status)) {
        /* 线程已经启动，先让它退出再关闭句柄，不能留下没有对象引用的线程。 */
        InterlockedExchange(&Disk->Media.Stop, 1);
        KeSetEvent(&Disk->Media.Event, IO_NO_INCREMENT, FALSE);
        (VOID)ZwWaitForSingleObject(Disk->Media.ThreadHandle, FALSE, NULL);
        ZwClose(Disk->Media.ThreadHandle);
        Disk->Media.ThreadHandle = NULL;
        Disk->Media.ThreadObject = NULL;
        return FALSE;
    }

    return TRUE;
}

static
VOID
DiskMediaWorkerStartRoutine(
    _In_ PVOID Context
)
{
    PYUME_DISK_MEDIA_WORKER worker;
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;

    worker = (PYUME_DISK_MEDIA_WORKER)Context;
    extension = (PDEVICE_CONTEXT)worker->DeviceExtension;
    disk = &extension->Disk[worker->TargetId];

    /* 卸载可能在这条 work item 排队后发生：这时不再建线程，直接回到
       NONE，让停止路径按「没有 worker」处理。 */
    if (InterlockedCompareExchange(&worker->Shutdown, 0, 0) == 0 &&
        DiskCreateMediaWorker(disk)) {
        InterlockedExchange(&worker->State, YUME_MEDIA_WORKER_READY);
    } else {
        InterlockedExchange(&worker->State, YUME_MEDIA_WORKER_NONE);
    }

    /* 停止路径在 State 停在 CREATING 时等这个事件：work item 无论成功还是
       失败都会走到这里。 */
    KeSetEvent(&worker->StartEvent, IO_NO_INCREMENT, FALSE);
}

VOID
DiskStartMediaWorker(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    if (InterlockedCompareExchange(&disk->Media.Shutdown, 0, 0) != 0) {
        return;
    }

    /* 先清事件再抢占 CREATING：这次创建不能继承上一次创建留下的置位状态，
       否则停止路径的“清事件 → 重读状态 → 等待”会立刻返回、再读 CREATING、
       再立刻返回，在 work item 真正跑起来之前空转。work item 先写 State
       再 SetEvent，所以停止路径清除之后看到的 CREATING 一定还会等到一次
       新的置位；抢不到 CREATING 的调用者清掉的信号也不会被任何等待者依赖
       （它们醒来会重读状态）。 */
    KeClearEvent(&disk->Media.StartEvent);
    if (InterlockedCompareExchange(
            &disk->Media.State,
            YUME_MEDIA_WORKER_CREATING,
            YUME_MEDIA_WORKER_NONE) != YUME_MEDIA_WORKER_NONE) {
        return;
    }

    /* 调用者可能跑在 HwStartIo 的 DISPATCH_LEVEL，建线程交给 work item。
       这一笔直写会先回落到批量路径，worker 就绪后的下一笔再走直写。 */
    ExQueueWorkItem(&disk->Media.StartWork, CriticalWorkQueue);
}

VOID
DiskInitializeMediaWorker(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    /* 每盘结构在 HwInitialize 初始化，线程等到建盘给出 section 视图才由
       work item 创建：MaxTargets 是 255，不能在这里无条件建线程。 */
    for (index = 0; index < extension->MaxTargets; ++index) {
        PYUME_DISK disk;

        disk = &extension->Disk[index];
        KeInitializeSpinLock(&disk->Media.QueueLock);
        KeInitializeSpinLock(&disk->Media.CopyLock);
        /* 锁外 DIRECT ACK 拷贝的跟踪链。只在初始化时清空：target 复用不
           重置它，旧实例的拷贝结束后会自己摘除条目。 */
        InitializeListHead(&disk->Media.DirectCopyRequests);
        InitializeListHead(&disk->Media.Queue);
        KeInitializeEvent(&disk->Media.Event, NotificationEvent, FALSE);
        KeInitializeEvent(&disk->Media.StartEvent, NotificationEvent, FALSE);
        ExInitializeWorkItem(
            &disk->Media.StartWork,
            DiskMediaWorkerStartRoutine,
            &disk->Media);
        disk->Media.DeviceExtension = DeviceExtension;
        disk->Media.TargetId = index;
        disk->Media.ThreadHandle = NULL;
        disk->Media.ThreadObject = NULL;
        disk->Media.Stop = 0;
        disk->Media.Shutdown = 0;
        disk->Media.State = YUME_MEDIA_WORKER_NONE;
    }
}

VOID
DiskShutdownMediaWorker(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    for (index = 0; index < extension->MaxTargets; ++index) {
        PYUME_DISK disk;
        PYUME_DISK_MEDIA_WORKER worker;
        LONG state;

        disk = &extension->Disk[index];
        worker = &disk->Media;

        /* 本代设备不再创建 worker：work item 若还没跑，下面等到它收尾后
           也不会再建出线程。 */
        InterlockedExchange(&worker->Shutdown, 1);

        /* 先等还没跑完的建线程 work item 收尾，否则它可能在下面停完线程
           之后才把新线程建出来。
           握手按「清事件 → 重读状态 → 再等」的顺序：work item 总是先写
           State 再 SetEvent，所以清完之后读到的 CREATING 一定对应一次还没
           发生的置位；上一次创建遗留的置位不会让这里空转。 */
        state = InterlockedCompareExchange(&worker->State, 0, 0);
        while (state == YUME_MEDIA_WORKER_CREATING) {
            KeClearEvent(&worker->StartEvent);
            state = InterlockedCompareExchange(&worker->State, 0, 0);
            if (state != YUME_MEDIA_WORKER_CREATING) {
                break;
            }
            KeWaitForSingleObject(
                &worker->StartEvent,
                Executive,
                KernelMode,
                FALSE,
                NULL);
            state = InterlockedCompareExchange(&worker->State, 0, 0);
        }
        if (state != YUME_MEDIA_WORKER_READY) {
            continue;
        }

        InterlockedExchange(&worker->Stop, 1);
        KeSetEvent(&worker->Event, IO_NO_INCREMENT, FALSE);

        /* 边界（C1/C3，接受）：被 join 的线程可能在 DiskPrepareMediaStaging
           的 MmProbeAndLockPages 里等可分页视图的页，而那页来自宿主介质。
           内层等介质是合法的 D 类边界，卸载路径接受“可能被介质拖住”，
           不为它加超时；StorageRelease 的 rundown 排空也顺着这条链等，
           同样不另加出口。 */
        KeWaitForSingleObject(
            worker->ThreadObject,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        ObDereferenceObject(worker->ThreadObject);
        worker->ThreadObject = NULL;

        if (worker->ThreadHandle != NULL) {
            ZwClose(worker->ThreadHandle);
            worker->ThreadHandle = NULL;
        }

        DiskDrainMediaQueue(extension, disk, STATUS_CANCELLED);
        InterlockedExchange(&worker->State, YUME_MEDIA_WORKER_NONE);
    }
}

VOID
DiskCancelQueuedMediaRequests(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    LIST_ENTRY local;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];
    InitializeListHead(&local);

    /* 还没开始的请求直接摘走、由这里完成。已经 Started 的那一笔由 worker
       结算，这里只标 Aborted：worker 在锁页之后、拷贝之前复查该标志，看到
       置位就跳过介质访问并按取消完成。两条路径不会完成同一笔 SRB。 */
    KeAcquireSpinLock(&disk->Media.QueueLock, &oldIrql);
    entry = disk->Media.Queue.Flink;
    while (entry != &disk->Media.Queue) {
        PLIST_ENTRY next;
        PYUME_MEDIA_REQUEST request;

        next = entry->Flink;
        request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
        if (Instance == 0ull || request->Instance == Instance) {
            if (!request->Started) {
                RemoveEntryList(entry);
                if (request->Write) {
                    DiskSignalFlushProgress(extension);
                }
                InsertTailList(&local, entry);
            } else {
                InterlockedExchange(&request->Aborted, 1);
            }
        }
        entry = next;
    }
    KeReleaseSpinLock(&disk->Media.QueueLock, oldIrql);

    /* 已经进入拷贝闸门的那一笔不能被标志打断，只能等它退出 CopyLock。
       拷贝在 DISPATCH_LEVEL 持锁完成（页已锁、不阻塞），所以这里的自旋有界；
       worker 持锁时同 CPU 不会被本路径抢占，不会自锁。取锁顺序
       WriteQueueLock（已释放）-> Media.CopyLock，和 worker 只取 CopyLock
       之间没有嵌套。 */
    KeAcquireSpinLock(&disk->Media.CopyLock, &oldIrql);
    KeReleaseSpinLock(&disk->Media.CopyLock, oldIrql);

    while (!IsListEmpty(&local)) {
        PYUME_MEDIA_REQUEST request;

        request = CONTAINING_RECORD(
            RemoveHeadList(&local),
            YUME_MEDIA_REQUEST,
            Link);
        DiskMediaCompleteRequest(extension, request, Status, 0u);
    }
}
