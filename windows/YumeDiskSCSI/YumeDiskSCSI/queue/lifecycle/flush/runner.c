#include "runner.h"

#include "drain.h"
#include "stop.h"
#include "..\\direct_copy\\barrier.h"
#include "..\\..\\..\\core\\memory.h"

/* Flush worker: SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 要等该 target 已接收的
   写全部被应用 ack。HwStartIo 不能阻塞，所以请求排队，由常驻线程轮询
   排空水位后完成 SRB。 */

#define YUME_FLUSH_TIMEOUT_MS 30000u
/* 弹出路径：在途写排空最多等 5 秒，交付 StopPending 后再等 3 秒接管 ack。
   两段预算分开计，最坏 8 秒；classpnp 会重试失败的 STOP，用户感知可能更长。 */
#define YUME_STOP_DRAIN_TIMEOUT_MS 5000u

static
VOID
DiskCompleteFlushRequest(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_FLUSH_REQUEST Request,
    _In_ BOOLEAN Success
)
{
    PSTORAGE_REQUEST_BLOCK srb;
    KIRQL oldIrql;
    BOOLEAN current;

    srb = (PSTORAGE_REQUEST_BLOCK)Request->Srb;

    if (Request->Stop && Request->TargetId < Extension->MaxTargets) {
        PYUME_DISK disk;

        disk = &Extension->Disk[Request->TargetId];
        KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
        current = DiskInstanceIsCurrent(disk, Request->Instance);
        if (current && !Success) {
            /* 失败要允许下一次弹出重走：在完成 SRB 之前清 EjectPending，
               classpnp 收到失败后重新下发的 STOP 会再次置位，不会被这里
               的清除抹掉。成功则保留，由系统随后的 unit 移除或 target
               重置来清。 */
            InterlockedExchange(&disk->EjectPending, 0);
        }
        KeReleaseSpinLock(&disk->InstanceLock, oldIrql);
    }

    if (srb != NULL) {
        srb->SrbStatus = Success ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
        StorPortNotification(RequestComplete, Extension, srb);
    }
}

static
VOID
DiskCancelFlushRequests(
    _In_ PDEVICE_CONTEXT Extension
)
{
    LIST_ENTRY local;
    PLIST_ENTRY entry;
    KIRQL oldIrql;

    InitializeListHead(&local);
    KeAcquireSpinLock(&Extension->FlushLock, &oldIrql);
    while (!IsListEmpty(&Extension->FlushList)) {
        entry = RemoveHeadList(&Extension->FlushList);
        InsertTailList(&local, entry);
    }
    KeReleaseSpinLock(&Extension->FlushLock, oldIrql);

    while (!IsListEmpty(&local)) {
        PYUME_FLUSH_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&local), YUME_FLUSH_REQUEST, Link);
        DiskCompleteFlushRequest(Extension, request, FALSE);
        DiskFree(request);
    }
}

static
VOID
DiskFlushThread(
    _In_ PVOID Context
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)Context;
    for (;;) {
        LIST_ENTRY local;
        BOOLEAN empty;
        KIRQL oldIrql;

        KeWaitForSingleObject(&extension->FlushEvent, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&extension->FlushStop, 1, 1) == 1) {
            break;
        }

        InitializeListHead(&local);
        KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
        while (!IsListEmpty(&extension->FlushList)) {
            InsertTailList(&local, RemoveHeadList(&extension->FlushList));
        }
        empty = IsListEmpty(&extension->FlushList);
        if (empty) {
            KeResetEvent(&extension->FlushEvent);
        }
        KeReleaseSpinLock(&extension->FlushLock, oldIrql);

        while (!IsListEmpty(&local)) {
            PYUME_FLUSH_REQUEST request;
            BOOLEAN drained;

            request = CONTAINING_RECORD(RemoveHeadList(&local), YUME_FLUSH_REQUEST, Link);
            /* DIRECT ACK 拷贝屏障：reset SRB 在 HwStartIo 的 DISPATCH 上不能
               阻塞，交给这里在 PASSIVE 等旧实例的拷贝结束。不能走下面的
               target 可见性短路：即使 target 已经在 reset 期间被复用，旧实例
               的 ACK 拷贝也必须先结束，否则 reset 的成功没有意义。等待范围
               由 reset 时定下的实例号和水位决定，复用后的新拷贝不算进来。 */
            if (request->WaitDirectAckCopies) {
                BOOLEAN idle;

                idle = DiskWaitDirectAckCopiesIdle(
                    extension,
                    request->TargetId,
                    request->Instance,
                    request->CopyWatermark,
                    request->TimeoutMs);
                DiskCompleteFlushRequest(extension, request, idle);
                DiskFree(request);
                continue;
            }

            /* target 在排队后已经被移除或复用：旧请求不再等这个实例的写，
               直接按成功完成，也不能交付 StopPending 或清新实例的状态。 */
            if (request->TargetId != YUME_FLUSH_ALL_TARGETS &&
                request->TargetId < extension->MaxTargets &&
                (!DiskIsTargetVisible(extension, (UCHAR)request->TargetId) ||
                 !DiskInstanceIsCurrent(
                     &extension->Disk[request->TargetId],
                     request->Instance))) {
                DiskCompleteFlushRequest(extension, request, TRUE);
                DiskFree(request);
                continue;
            }

            drained = DiskWaitFlushDrained(
                extension,
                request->TargetId,
                request->WatermarkEventId,
                request->TimeoutMs);
            if (drained && request->Stop) {
                drained = DiskWaitStopAck(
                    extension,
                    request->TargetId,
                    request->Instance);
            }
            DiskCompleteFlushRequest(extension, request, drained);
            DiskFree(request);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID
DiskInitializeFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    NTSTATUS status;

    KeInitializeSpinLock(&Extension->FlushLock);
    InitializeListHead(&Extension->FlushList);
    KeInitializeEvent(&Extension->FlushEvent, NotificationEvent, FALSE);
    Extension->FlushStop = 0;
    Extension->FlushThreadHandle = NULL;
    Extension->FlushThreadObject = NULL;

    status = PsCreateSystemThread(
        &Extension->FlushThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DiskFlushThread,
        Extension);
    if (!NT_SUCCESS(status)) {
        Extension->FlushThreadHandle = NULL;
        return;
    }

    (VOID)ObReferenceObjectByHandle(
        Extension->FlushThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        KernelMode,
        &Extension->FlushThreadObject,
        NULL);
}

VOID
DiskShutdownFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    InterlockedExchange(&Extension->FlushStop, 1);
    KeSetEvent(&Extension->FlushEvent, IO_NO_INCREMENT, FALSE);

    if (Extension->FlushThreadObject != NULL) {
        KeWaitForSingleObject(
            Extension->FlushThreadObject,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        ObDereferenceObject(Extension->FlushThreadObject);
        Extension->FlushThreadObject = NULL;
    }

    if (Extension->FlushThreadHandle != NULL) {
        ZwClose(Extension->FlushThreadHandle);
        Extension->FlushThreadHandle = NULL;
    }

    DiskCancelFlushRequests(Extension);
}

/* START STOP UNIT(LoEj=1)：排进同一个 worker，先等排空再等接管 ack。 */
BOOLEAN
DiskQueueAdoptEjectSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_FLUSH_REQUEST request;
    KIRQL oldIrql;
    KIRQL instanceIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (extension->FlushThreadHandle == NULL ||
        TargetId >= extension->MaxTargets) {
        return FALSE;
    }

    request = (PYUME_FLUSH_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return FALSE;
    }
    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->TimeoutMs = YUME_STOP_DRAIN_TIMEOUT_MS;
    request->Stop = TRUE;
    /* 在 InstanceLock 下确认 target 仍是当前实例，再在写队列锁内置位并取
       水位：已入队的写 EventId 都不大于水位，之后到达的写（批量写和
       denseMem 直写）在同一把锁下看到 EjectPending 而被拒绝。两层锁顺序
       固定为 InstanceLock -> WriteQueueLock。 */
    KeAcquireSpinLock(&extension->Disk[TargetId].InstanceLock, &instanceIrql);
    if (!DiskIsTargetVisible(extension, (UCHAR)TargetId) ||
        extension->Disk[TargetId].Removing) {
        KeReleaseSpinLock(&extension->Disk[TargetId].InstanceLock, instanceIrql);
        DiskFree(request);
        return FALSE;
    }

    KeAcquireSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
    InterlockedExchange(&extension->Disk[TargetId].EjectPending, 1);
    request->Instance = DiskSnapshotInstance(&extension->Disk[TargetId]);
    request->WatermarkEventId =
        (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
    KeReleaseSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);
    KeReleaseSpinLock(&extension->Disk[TargetId].InstanceLock, instanceIrql);

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

BOOLEAN
DiskQueueFlushSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_FLUSH_REQUEST request;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (extension->FlushThreadHandle == NULL) {
        return FALSE;
    }

    request = (PYUME_FLUSH_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return FALSE;
    }
    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->TimeoutMs = YUME_FLUSH_TIMEOUT_MS;
    if (TargetId != YUME_FLUSH_ALL_TARGETS && TargetId < extension->MaxTargets) {
        /* 单 target flush：在写队列锁下取水位，已入队的写都落在水位之前。 */
        KeAcquireSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, &oldIrql);
        request->Instance = DiskSnapshotInstance(&extension->Disk[TargetId]);
        request->WatermarkEventId =
            (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
        KeReleaseSpinLock(&extension->Disk[TargetId].Queue.WriteQueueLock, oldIrql);
    } else {
        request->WatermarkEventId =
            (UINT64)InterlockedCompareExchange64(&extension->NextEventId, 0, 0);
    }

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}
