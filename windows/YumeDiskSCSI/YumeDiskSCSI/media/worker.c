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
        KeReleaseSpinLock(&Disk->Media.QueueLock, oldIrql);

        request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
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
                disk->Present &&
                disk->Configured &&
                !disk->Removing) {
                result = DiskMediaTransfer(
                    disk,
                    request->Lba,
                    request->DataLength,
                    (PUCHAR)request->Srb->DataBuffer,
                    request->Write);
                switch (result) {
                case YumeMediaServed:
                    status = STATUS_SUCCESS;
                    completed = request->DataLength;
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
            }

            KeAcquireSpinLock(&worker->QueueLock, &oldIrql);
            RemoveEntryList(&request->Link);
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
            disk->Removing ||
            !disk->Present ||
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
    if (InterlockedCompareExchange(
            &disk->Media.State,
            YUME_MEDIA_WORKER_CREATING,
            YUME_MEDIA_WORKER_NONE) != YUME_MEDIA_WORKER_NONE) {
        return;
    }

    /* 调用者可能跑在 HwStartIo 的 DISPATCH_LEVEL，建线程交给 work item。
       这一笔直写会先回落到批量路径，worker 就绪后的下一笔再走直写。 */
    KeClearEvent(&disk->Media.StartEvent);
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
           之后才把新线程建出来。 */
        state = InterlockedCompareExchange(&worker->State, 0, 0);
        while (state == YUME_MEDIA_WORKER_CREATING) {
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

    /* 只摘还没开始的请求；worker 已经标记 Started 的那一笔由 worker 自己
       结算，这里动它会让同一笔 SRB 完成两次。 */
    KeAcquireSpinLock(&disk->Media.QueueLock, &oldIrql);
    entry = disk->Media.Queue.Flink;
    while (entry != &disk->Media.Queue) {
        PLIST_ENTRY next;
        PYUME_MEDIA_REQUEST request;

        next = entry->Flink;
        request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
        if (!request->Started &&
            (Instance == 0ull || request->Instance == Instance)) {
            RemoveEntryList(entry);
            InsertTailList(&local, entry);
        }
        entry = next;
    }
    KeReleaseSpinLock(&disk->Media.QueueLock, oldIrql);

    while (!IsListEmpty(&local)) {
        PYUME_MEDIA_REQUEST request;

        request = CONTAINING_RECORD(
            RemoveHeadList(&local),
            YUME_MEDIA_REQUEST,
            Link);
        DiskMediaCompleteRequest(extension, request, Status, 0u);
    }
}
