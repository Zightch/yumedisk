#include "stop.h"

#include "..\\..\\event\\event.h"

#define YUME_STOP_ACK_TIMEOUT_MS 3000u

/* 弹出 SRB 的第二段等待：先在途写排空（由 worker 调用 drain.h），再交付
   StopPending 让应用把 staging 接管到自己的缓冲，等它回 AdoptStagingAck。
   3 秒内没有 ack 或 ack 报错都按弹出失败处理：撤掉还没交付的事件，设备
   保留，应用状态不变。每次等待取一个新的 attempt 写进 StopPending 的
   Flags，ack 在 Reserved 里回显；只有编号一致才接受，上一次超时后才到的
   ack 不会落进新的等待窗口。事件、撤事件都用入队时的实例号复查，target
   复用后旧实例的等待不会碰新盘。 */
BOOLEAN
DiskWaitStopAck(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance
)
{
    LARGE_INTEGER timeout;
    NTSTATUS status;
    BOOLEAN accepted;
    UINT32 attempt;
    PYUME_DISK disk;
    KIRQL oldIrql;

    if (TargetId >= Extension->MaxTargets) {
        return FALSE;
    }

    disk = &Extension->Disk[TargetId];
    if (!DiskInstanceIsCurrent(disk, Instance)) {
        return FALSE;
    }

    KeClearEvent(&disk->AdoptAckEvent);
    InterlockedExchange(&disk->AdoptAckStatus, STATUS_PENDING);
    /* attempt 和等待标志在同一个临界区里设置：ack 处理端也在这把锁下
       比较两者，不会出现新 attempt 已经生效、等待标志还是上一次的窗口。 */
    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    attempt = (UINT32)InterlockedIncrement(&disk->StopAttempt);
    InterlockedExchange(&disk->StopAckWaiting, 1);
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    DiskDeliverEventOrLatch(
        Extension,
        TargetId,
        Instance,
        YumeDiskDiskEventStopPending,
        STATUS_SUCCESS,
        attempt);

    timeout.QuadPart = -(LONGLONG)YUME_STOP_ACK_TIMEOUT_MS * 10000;
    status = KeWaitForSingleObject(
        &disk->AdoptAckEvent,
        Executive,
        KernelMode,
        FALSE,
        &timeout);
    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    InterlockedExchange(&disk->StopAckWaiting, 0);
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    accepted = status == STATUS_SUCCESS && disk->AdoptAckStatus == STATUS_SUCCESS;
    /* 等待期间 target 可能已经被复用：旧实例的弹出不能算成功，否则会去清
       新实例的 EjectPending。 */
    if (!DiskInstanceIsCurrent(disk, Instance)) {
        accepted = FALSE;
    }
    if (!accepted) {
        /* 应用可能已经把记录移出 staging；驱动按失败处理，事件不能再补发。
           清 latch 时连同保存的 attempt 一起清掉，下一次弹出重新取号。 */
        DiskDiscardStopEvent(Extension, TargetId, Instance);
    }
    return accepted;
}
