#include "watermark.h"

#include "..\\..\\write\\write.h"

UINT64
DiskDirectCopyWatermark(
    _In_ PDEVICE_CONTEXT Extension
)
{
    return (UINT64)InterlockedCompareExchange64(&Extension->NextEventId, 0, 0);
}

BOOLEAN
DiskDirectCopyPendingFor(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Instance,
    _In_ UINT64 Watermark
)
{
    PLIST_ENTRY entry;
    BOOLEAN found;
    KIRQL oldIrql;

    found = FALSE;
    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    for (entry = Disk->Media.DirectCopyRequests.Flink;
         entry != &Disk->Media.DirectCopyRequests;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, CopyLink);
        if (request->EventId <= Watermark &&
            (Instance == 0ull || request->Instance == Instance)) {
            found = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);
    return found;
}

UINT64
DiskPauseDirectWritesAndReadWatermark(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _Out_ UINT64* PausedInstance
)
{
    PYUME_DISK disk;
    KIRQL instanceIrql;
    KIRQL oldIrql;
    UINT64 watermark;

    disk = &Extension->Disk[TargetId];
    /* 锁顺序固定为 InstanceLock -> WriteQueueLock，和 BeginTargetInstance /
       CompleteTargetPending 一致。持 InstanceLock 期间实例号不会变，暂停
       计数和实例号因此属于同一个实例：BeginTargetInstance 要么排在这次
       暂停之前（它先把计数清 0，本次暂停拿到新实例号），要么排在之后
       （它递增实例号并清 0，本次 resume 的令牌随即过期）。 */
    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    disk->DirectWritePause++;
    *PausedInstance = DiskSnapshotInstance(disk);
    watermark = DiskDirectCopyWatermark(Extension);
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
    return watermark;
}

VOID
DiskResumeDirectWrites(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 PausedInstance
)
{
    PYUME_DISK disk;
    KIRQL instanceIrql;
    KIRQL oldIrql;

    disk = &Extension->Disk[TargetId];
    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    /* 实例号不同：target 已被复用，BeginTargetInstance 已把暂停计数清 0，
       这次 resume 不能碰新实例的计数。计数大于 0 同时挡住拆除路径清 0 后
       的迟到 resume，保证不会减成 -1。 */
    if (DiskSnapshotInstance(disk) == PausedInstance &&
        disk->DirectWritePause > 0) {
        disk->DirectWritePause--;
    }
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
}
