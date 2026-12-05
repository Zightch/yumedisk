#include "barrier.h"

#include "watermark.h"
#include "..\\..\\..\\core\\memory.h"

static
BOOLEAN
DiskAnyDirectCopyPending(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark
)
{
    ULONG first;
    ULONG last;
    ULONG index;

    if (TargetId == YUME_FLUSH_ALL_TARGETS) {
        first = 0;
        last = Extension->MaxTargets;
    } else {
        if (TargetId >= Extension->MaxTargets) {
            return FALSE;
        }
        first = TargetId;
        last = TargetId + 1;
    }

    for (index = first; index < last; ++index) {
        if (DiskDirectCopyPendingFor(&Extension->Disk[index], Instance, Watermark)) {
            return TRUE;
        }
    }

    return FALSE;
}

/* reset/abort 的等待端。只能在 PASSIVE_LEVEL 调：DIRECT ACK 拷贝在提交者
   进程上下文里完成，自旋等会和被抢占的 ACK 线程互相卡死。
   没有 deadline：这里等的是驱动自己的 RtlCopyMemory（见 settle.c），拷贝
   有界、页已锁，完成方在请求离开 DirectCopyRequests 的同一临界区里
   SetEvent。reset 之前接受的写已经在 DiskAbortTargetPending 的暂停/水位
   里处理过，之后到达的写 EventId 更大，不会进入这次等待；等待对象只有
   EventId <= Watermark 且属于指定实例的拷贝。
   唤醒事件由调用者提供，并且只有该调用者清除：两个等待方（flush worker、
   HwResetBus）可能同时等同一批拷贝，共用一个事件会互相吃掉唤醒。
   返回 FALSE 只表示当前 IRQL 不允许等待，不是超时。 */
BOOLEAN
DiskWaitDirectAckCopiesIdle(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark,
    _In_ PKEVENT Wake
)
{
    if (KeGetCurrentIrql() >= DISPATCH_LEVEL) {
        return FALSE;
    }

    for (;;) {
        /* 先清再检查：若此时仍有未结束的拷贝，它结束时的 SetEvent 一定排在
           这次清除之后，不会丢掉唤醒；若已经没有拷贝，直接返回，等不到
           的信号也就不重要。 */
        KeClearEvent(Wake);
        if (!DiskAnyDirectCopyPending(Extension, TargetId, Instance, Watermark)) {
            return TRUE;
        }
        KeWaitForSingleObject(Wake, Executive, KernelMode, FALSE, NULL);
    }
}

/* 把 reset/abort SRB 交给 PASSIVE 的 flush worker 等 DIRECT ACK 拷贝排空。
   HwStartIo 在 DISPATCH 不能阻塞，SRB 由 worker 在拷贝结束后完成。
   TargetId、Instance 和 Watermark 是 reset 时摘除临界区里定下的等待范围：
   只等这个实例、这个水位之前的拷贝。
   入队和停止在同一把 FlushLock 内判定：停止路径先在这把锁内置 FlushStop，
   所以停止之后不会再有请求插进一个已经被扫过的链表；停止之前入队的请求
   由 DiskShutdownFlushWorker 的 DiskCancelFlushRequests 按失败完成。
   前提（StorPort 契约）：HwFreeAdapterResources 之前端口驱动不再投递新的
   HwStartIo；这里的检查只负责与停止串行化，不再靠无锁的线程句柄去猜。 */
BOOLEAN
DiskQueueDirectAckBarrierSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark
)
{
    PDEVICE_CONTEXT extension;
    PYUME_FLUSH_REQUEST request;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    request = (PYUME_FLUSH_REQUEST)DiskAlloc(sizeof(*request));
    if (request == NULL) {
        return FALSE;
    }

    RtlZeroMemory(request, sizeof(*request));
    request->Srb = Srb;
    request->TargetId = TargetId;
    request->Instance = Instance;
    request->CopyWatermark = Watermark;
    request->WaitDirectAckCopies = TRUE;

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    if (extension->FlushStop != 0) {
        KeReleaseSpinLock(&extension->FlushLock, oldIrql);
        DiskFree(request);
        return FALSE;
    }
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}
