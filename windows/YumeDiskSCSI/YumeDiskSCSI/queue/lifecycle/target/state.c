#include "state.h"

#include "pending.h"

/* 调用者持有 target 的 InstanceLock。三个队列各自用自己的锁，锁顺序固定为
   InstanceLock -> EventSlot/ReadQueue/WriteQueue。CreateDisk 复用 target 时
   在 InstanceLock 内调用，事件投递和 pending 结算也在同一把锁下复查实例号，
   所以重置不会和旧实例的迟到操作交错。 */
static
VOID
DiskResetQueueTargetStateLocked(
    _Inout_ PYUME_DISK Disk
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Disk->EventSlot.Lock, &oldIrql);
    Disk->EventSlot.PendingSrb = NULL;
    Disk->EventSlot.PendingToken = 0ull;
    Disk->EventSlot.PendingCompletionContext = 0ull;
    Disk->EventSlot.PendingCompletionRoutine = 0ull;
    Disk->EventSlot.SlotId = 0ull;
    Disk->EventSlot.KernelVa = 0ull;
    Disk->EventSlot.Capacity = 0u;
    Disk->PendingStopEvent = 0;
    Disk->PendingStopEventStatus = 0;
    Disk->PendingStopEventAttempt = 0;
    Disk->PendingTargetRemoved = 0;
    Disk->PendingTargetRemovedStatus = 0;
    InterlockedExchange(&Disk->AdoptAckStatus, STATUS_PENDING);
    InterlockedExchange(&Disk->StopAckWaiting, 0);
    KeReleaseSpinLock(&Disk->EventSlot.Lock, oldIrql);

    /* SystemConfirmed 属于实例级状态，不放在 EventSlot.Lock 里：它和所有
       置位路径（INQUIRY / PnP start）一样只由 InstanceLock 串行化，复位与
       置位因此是同一把锁下的顺序，不会出现两者交错的中间态。归属判断本身
       仍是 defs.h 里写下的 PnP 契约（通知不带实例号）。调用者已经持有
       InstanceLock。 */
    InterlockedExchange(&Disk->SystemConfirmed, 0);

    KeAcquireSpinLock(&Disk->Queue.ReadQueueLock, &oldIrql);
    InitializeListHead(&Disk->Queue.PostedReadBatches);
    InitializeListHead(&Disk->Queue.PendingReads);
    Disk->Queue.PendingReadCount = 0;
    Disk->Queue.LastReadGroup = 0;
    KeReleaseSpinLock(&Disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    InitializeListHead(&Disk->Queue.PostedWriteBatches);
    InitializeListHead(&Disk->Queue.PendingWrites);
    Disk->Queue.PendingWriteCount = 0;
    Disk->Queue.WriteSlotPayloadBytes = 0;
    /* reset 的暂停计数必须随实例一起归零：否则一次中断的 abort 会让新实例
       永久拒绝直接写。abort 自身仍然成对 ++/--，这里只清残留。 */
    Disk->DirectWritePause = 0;
    InterlockedExchange(&Disk->EjectPending, 0);
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);
}

VOID
DiskBeginTargetInstance(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];

    /* 先递增实例号再重置状态：旧的异步操作即使已经取了快照，也会在
       InstanceLock 内发现自己不是当前实例而退出。 */
    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    (VOID)InterlockedIncrement64(&disk->Instance);
    DiskResetQueueTargetStateLocked(disk);
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);
}

VOID
DiskInitializeQueueState(
    _Out_ PDEVICE_CONTEXT Extension
)
{
    ULONG index;

    Extension->NextEventId = 0;

    for (index = 0; index < Extension->MaxTargets; ++index) {
        /* 锁由 DiskInitializeAdapter 在本函数之前初始化。 */
        DiskResetQueueTargetStateLocked(&Extension->Disk[index]);
        KeInitializeEvent(
            &Extension->Disk[index].AdoptAckEvent,
            NotificationEvent,
            FALSE);
    }
}

/* 拆除时的队列清理。DiskCompleteAllPending 已经完成了 pending SRB 和事件
   槽；这里负责它不碰的 posted 读/写批：在 InstanceLock 内摘链并重置状态，
   锁外按给定状态完成 slot owner。写批还有 payload 在锁外写时只置
   CancelRequested，由最后一个排水线程完成，不能在这里释放（否则排水会碰到
   已释放的批）。

   清理在 cleanup 路径上跑在 DISPATCH（HwStartIo 的 RemoveAllDisks），在
   adapter 卸载路径上跑在 PASSIVE；两种情况下 completion 都在所有锁外调用，
   IRQL 不高于 DISPATCH，符合 DiskCompleteSlot / DiskCompleteWriteBatch 的
   要求。 */
#if DBG
#define YUMEDISK_CLOSE_SWEEP_BUGCHECK_CODE 0xE2u
#define YUMEDISK_CLOSE_SWEEP_SIGNATURE 'YDCS'

/* Debug-only sweep audit. Called with InstanceLock held, after the posted
   batches were detached and before the queues are reset. Every queue must be
   empty and every pending count zero; a residual means the cleanup path lost
   an owner and the driver would otherwise reset the evidence away. Queue locks
   are taken in the normal InstanceLock -> queue order. */
static
ULONG
DiskCheckSweepResidualLocked(
    _In_ PYUME_DISK Disk
)
{
    ULONG residual;
    KIRQL oldIrql;

    residual = 0u;

    KeAcquireSpinLock(&Disk->Queue.ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&Disk->Queue.PostedReadBatches)) {
        residual |= 0x01u;
    }
    if (!IsListEmpty(&Disk->Queue.PendingReads)) {
        residual |= 0x02u;
    }
    if (Disk->Queue.PendingReadCount != 0) {
        residual |= 0x04u;
    }
    KeReleaseSpinLock(&Disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    if (!IsListEmpty(&Disk->Queue.PostedWriteBatches)) {
        residual |= 0x10u;
    }
    if (!IsListEmpty(&Disk->Queue.PendingWrites)) {
        residual |= 0x20u;
    }
    if (Disk->Queue.PendingWriteCount != 0) {
        residual |= 0x40u;
    }
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);

    return residual;
}
#endif

VOID
DiskFreeQueuedStateForInstances(
    _In_ PVOID DeviceExtension,
    _In_opt_ const UINT64* ExpectedInstances,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        LIST_ENTRY readBatches;
        LIST_ENTRY writeBatches;
        UINT64 expectedInstance;
        BOOLEAN touched;

        InitializeListHead(&readBatches);
        InitializeListHead(&writeBatches);
        expectedInstance = (ExpectedInstances != NULL) ? ExpectedInstances[index] : 0ull;
        touched = FALSE;

        KeAcquireSpinLock(&extension->Disk[index].InstanceLock, &oldIrql);
        if (DiskInstanceIsCurrent(&extension->Disk[index], expectedInstance)) {
            DiskDetachPostedBatchesLocked(
                &extension->Disk[index],
                &readBatches,
                &writeBatches);
#if DBG
            {
                ULONG residual = DiskCheckSweepResidualLocked(&extension->Disk[index]);

                if (residual != 0u) {
                    /* Keep the queues intact in the dump: this is the state the
                       sweep should have emptied. Parameter 2 is the target,
                       parameter 3 the residual bitmask. */
                    KeBugCheckEx(
                        YUMEDISK_CLOSE_SWEEP_BUGCHECK_CODE,
                        (ULONG_PTR)YUMEDISK_CLOSE_SWEEP_SIGNATURE,
                        (ULONG_PTR)index,
                        (ULONG_PTR)residual,
                        0);
                }
            }
#endif
            DiskResetQueueTargetStateLocked(&extension->Disk[index]);
            touched = TRUE;
        }
        KeReleaseSpinLock(&extension->Disk[index].InstanceLock, oldIrql);

        if (touched) {
            /* 完成会回调 KMDF，必须在 InstanceLock 和队列锁之外。 */
            DiskCompleteDetachedPostedBatches(
                DeviceExtension,
                &readBatches,
                &writeBatches,
                Status);
        }
    }
}

VOID
DiskFreeQueuedState(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
)
{
    DiskFreeQueuedStateForInstances(DeviceExtension, NULL, Status);
}
