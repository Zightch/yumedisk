#include "barrier.h"

#include "watermark.h"
#include "..\\..\\..\\core\\memory.h"

#define YUME_DIRECT_ACK_POLL_MS 1u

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
   一次 reset/barrier 只算一个 deadline：所有 target 的检查、每次唤醒和剩余
   等待共享同一份预算，不会给每个 target/每次唤醒重新给足 TimeoutMs，总等待
   因此不超过一次 TimeoutMs。等待对象只有 EventId <= Watermark 且属于指定
   实例的拷贝；reset 之后才被接受的新写 EventId 更大，不会延长这次等待。
   超时返回 FALSE，调用方按失败完成 reset，不能报成功。 */
BOOLEAN
DiskWaitDirectAckCopiesIdle(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark,
    _In_ ULONG TimeoutMs
)
{
    LONGLONG deadline;

    if (KeGetCurrentIrql() >= DISPATCH_LEVEL) {
        return FALSE;
    }

    deadline = (LONGLONG)KeQueryInterruptTime() + ((LONGLONG)TimeoutMs * 10000);

    for (;;) {
        LONGLONG remaining;
        LARGE_INTEGER interval;

        if (!DiskAnyDirectCopyPending(Extension, TargetId, Instance, Watermark)) {
            return TRUE;
        }

        remaining = deadline - (LONGLONG)KeQueryInterruptTime();
        if (remaining <= 0) {
            return FALSE;
        }

        /* DIRECT ACK 拷贝完成于各自的提交者线程，没有跨 target 的统一事件
           可等；用 1 ms 轮询，但睡眠长度不超过同一 deadline 的剩余预算。 */
        if (remaining > ((LONGLONG)YUME_DIRECT_ACK_POLL_MS * 10000)) {
            remaining = (LONGLONG)YUME_DIRECT_ACK_POLL_MS * 10000;
        }
        interval.QuadPart = -remaining;
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
}

/* 把 reset/abort SRB 交给 PASSIVE 的 flush worker 等 DIRECT ACK 拷贝排空。
   HwStartIo 在 DISPATCH 不能阻塞，SRB 由 worker 在拷贝结束后完成；超时按
   失败完成，绝不把“还在改介质”的 reset 报成成功。TargetId、Instance 和
   Watermark 是 reset 时摘除临界区里定下的等待范围：只等这个实例、这个
   水位之前的拷贝。 */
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
    request->Instance = Instance;
    request->CopyWatermark = Watermark;
    request->TimeoutMs = YUME_DIRECT_ACK_COPY_TIMEOUT_MS;
    request->WaitDirectAckCopies = TRUE;

    KeAcquireSpinLock(&extension->FlushLock, &oldIrql);
    InsertTailList(&extension->FlushList, &request->Link);
    KeReleaseSpinLock(&extension->FlushLock, oldIrql);
    KeSetEvent(&extension->FlushEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}
