#include "pending.h"

#include "..\\..\\event\\event.h"
#include "..\\..\\read\\read.h"
#include "..\\..\\slot\\slot.h"
#include "..\\..\\write\\write.h"
#include "..\\..\\..\\core\\memory.h"

static
VOID
DiskCompleteTargetPendingInternal(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS IoStatus,
    _In_ NTSTATUS EventSlotStatus,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    LIST_ENTRY readRequests;
    LIST_ENTRY readBatches;
    LIST_ENTRY writeRequests;
    LIST_ENTRY writeBatches;
    KIRQL instanceIrql;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets) {
        return;
    }

    disk = &extension->Disk[TargetId];

    /* 实例号检查和列表摘除在同一把锁内完成：CreateDisk 复用 target 时也
       在这把锁内递增实例号并重置队列，旧 PnP 移除/宿主 RemoveDisk 的结算
       因此不会摘到新实例的请求。 */
    KeAcquireSpinLock(&disk->InstanceLock, &instanceIrql);
    if (!DiskInstanceIsCurrent(disk, ExpectedInstance)) {
        KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);
        return;
    }

    InitializeListHead(&readRequests);
    InitializeListHead(&readBatches);
    InitializeListHead(&writeRequests);
    InitializeListHead(&writeBatches);

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingReads)) {
        readRequests = disk->Queue.PendingReads;
        readRequests.Blink->Flink = &readRequests;
        readRequests.Flink->Blink = &readRequests;
        InitializeListHead(&disk->Queue.PendingReads);
    }
    if (!IsListEmpty(&disk->Queue.PostedReadBatches)) {
        readBatches = disk->Queue.PostedReadBatches;
        readBatches.Blink->Flink = &readBatches;
        readBatches.Flink->Blink = &readBatches;
        InitializeListHead(&disk->Queue.PostedReadBatches);
    }
    disk->Queue.PendingReadCount = 0;
    disk->Queue.PendingReadIssuedCount = 0;
    disk->Queue.PostedReadSlotCount = 0;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingWrites)) {
        PLIST_ENTRY entry;

        writeRequests = disk->Queue.PendingWrites;
        writeRequests.Blink->Flink = &writeRequests;
        writeRequests.Flink->Blink = &writeRequests;
        InitializeListHead(&disk->Queue.PendingWrites);

        /* 摘除时在锁内落好最终状态并清 Queued：直接 ACK 可能在锁外拷贝，
           它在锁内据此判断 SRB 已由这条路径接管，不能重复完成。 */
        for (entry = writeRequests.Flink;
             entry != &writeRequests;
             entry = entry->Flink) {
            PYUME_WRITE_REQUEST request;

            request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
            request->FinalStatus = IoStatus;
            InterlockedExchange(&request->Queued, FALSE);
        }
    }
    if (!IsListEmpty(&disk->Queue.PostedWriteBatches)) {
        writeBatches = disk->Queue.PostedWriteBatches;
        writeBatches.Blink->Flink = &writeBatches;
        writeBatches.Flink->Blink = &writeBatches;
        InitializeListHead(&disk->Queue.PostedWriteBatches);
    }
    disk->Queue.PendingWriteCount = 0;
    disk->Queue.PostedWriteSlotCount = 0;
    disk->Queue.WriteSlotPayloadBytes = 0;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);

    while (!IsListEmpty(&readRequests)) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&readRequests), YUME_READ_REQUEST, Link);
        DiskCompleteReadRequest(DeviceExtension, request, IoStatus);
    }

    while (!IsListEmpty(&readBatches)) {
        PYUME_READ_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&readBatches), YUME_READ_BATCH, Link);
        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa)->EventCount =
            batch->NextSlot;
        ((PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa)->PendingReadCount = 0;
        DiskCompleteSlot(DeviceExtension, &batch->Owner, IoStatus);
        DiskFree(batch);
    }

    while (!IsListEmpty(&writeRequests)) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&writeRequests), YUME_WRITE_REQUEST, Link);
        /* DirectCopiesPending 只在 0 或“还有拷贝在跑”之间变化，且不会再
           增加：请求已经离开 PendingWrites，ACK 找不到它。计数只在
           WriteQueueLock 内增减，这里已释放该锁，用 Interlocked 读拿到完整
           快照：非零说明至少一个拷贝仍持有引用，只归还队列所有权，最后一个
           拷贝会按上面写好的 FinalStatus 完成 SRB；零说明没有拷贝会再出现，
           由这里完成。两条路径都受 Completed 保护，不会完成两次。 */
        if (InterlockedCompareExchange(&request->DirectCopiesPending, 0, 0) != 0) {
            DiskReleaseWriteRequest(request);
        } else {
            DiskCompleteWriteRequest(DeviceExtension, request);
        }
    }

    while (!IsListEmpty(&writeBatches)) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(&writeBatches), YUME_WRITE_BATCH, Link);
        DiskCompleteWriteBatch(DeviceExtension, batch, batch->NextSlot, 0u, IoStatus);
    }

    /* 有事件记录时走 latch：没有挂起的 slot 也不会丢，等应用下一次投递。
       投递函数会再查一次实例号：如果 target 在结算期间被复用，旧实例的
       TargetRemoved/StopPending 直接丢弃。 */
    if (EventRecord != NULL) {
        DiskDeliverEventOrLatch(
            DeviceExtension,
            TargetId,
            ExpectedInstance,
            EventRecord->EventKind,
            EventRecord->Status,
            EventRecord->Flags);
    } else {
        DiskCompletePendingEventSlot(
            DeviceExtension,
            TargetId,
            ExpectedInstance,
            EventSlotStatus,
            NULL);
    }
}

VOID
DiskCompleteTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status
)
{
    DiskCompleteTargetPendingInternal(
        DeviceExtension,
        TargetId,
        ExpectedInstance,
        Status,
        Status,
        NULL);
}

VOID
DiskCompleteTargetPendingWithEvent(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS IoStatus,
    _In_ const YUMEDISK_DISK_EVENT* EventRecord
)
{
    DiskCompleteTargetPendingInternal(
        DeviceExtension,
        TargetId,
        ExpectedInstance,
        IoStatus,
        STATUS_SUCCESS,
        EventRecord);
}

VOID
DiskCompleteAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        /* 0 表示不校验实例：session close / bus reset 覆盖所有 target。 */
        DiskCompleteTargetPending(DeviceExtension, index, 0ull, Status);
    }
}
