#include "pending.h"

#include "..\\..\\event\\event.h"
#include "..\\..\\read\\read.h"
#include "..\\..\\slot\\slot.h"
#include "..\\..\\write\\write.h"
#include "..\\..\\..\\core\\memory.h"

/* 把投递表上的写批摘到本地链表。InFlight == 0 的批没有锁外 payload 窗口，
   整批交给调用者在锁外完成；InFlight != 0 的批仍被排水片段引用，只从投递
   表摘掉、把 Link 做成自环（排水随后的 RemoveEntryList 成为空操作）并置
   CancelRequested，由最后一个写完槽的排水线程完成并释放。调用者必须持有
   WriteQueueLock。 */
static
VOID
DiskDetachWriteBatchesLocked(
    _Inout_ PLIST_ENTRY PostedWriteBatches,
    _Inout_ PLIST_ENTRY WriteBatches
)
{
    while (!IsListEmpty(PostedWriteBatches)) {
        PLIST_ENTRY entry;
        PYUME_WRITE_BATCH batch;

        entry = RemoveHeadList(PostedWriteBatches);
        batch = CONTAINING_RECORD(entry, YUME_WRITE_BATCH, Link);
        if (batch->InFlight == 0) {
            InsertTailList(WriteBatches, &batch->Link);
        } else {
            InitializeListHead(&batch->Link);
            batch->CancelRequested = TRUE;
        }
    }
}

/* 结算一个 target 的 pending 状态。CompletePostedBatches 区分两类调用者，
   两者的所有权边界必须保持清晰：
   - TRUE：per-target 移除 / abort / reset。pending SRB 在这里结算；posted
     读批整批摘走，posted 写批按 DiskDetachWriteBatchesLocked 的规则分成
     “立即完成”和“留给排水片段完成”两类，因为排水线程在 WriteQueueLock
     外写 payload，批对象仍归它所有。
   - FALSE：全 target 的 cleanup（DiskCompleteAllPending）只完成 pending SRB
     和 pending event slot。posted 读/写批原样留在队列里，紧接着由
     DiskFreeQueuedState 调用 DiskDetachPostedBatchesLocked 摘除并完成。
   两条路径都在同一把队列锁内摘链，谁先摘到谁负责完成，不会重复完成同一个
   owner。 */
static
VOID
DiskCompleteTargetPendingInternal(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS IoStatus,
    _In_ NTSTATUS EventSlotStatus,
    _In_opt_ const YUMEDISK_DISK_EVENT* EventRecord,
    _In_ BOOLEAN CompletePostedBatches
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    LIST_ENTRY readRequests;
    LIST_ENTRY readBatches;
    LIST_ENTRY writeRequests;
    LIST_ENTRY writeRequestsToComplete;
    LIST_ENTRY writeRequestsToRelease;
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
    InitializeListHead(&writeRequestsToComplete);
    InitializeListHead(&writeRequestsToRelease);
    InitializeListHead(&writeBatches);

    KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingReads)) {
        readRequests = disk->Queue.PendingReads;
        readRequests.Blink->Flink = &readRequests;
        readRequests.Flink->Blink = &readRequests;
        InitializeListHead(&disk->Queue.PendingReads);
    }
    if (CompletePostedBatches && !IsListEmpty(&disk->Queue.PostedReadBatches)) {
        readBatches = disk->Queue.PostedReadBatches;
        readBatches.Blink->Flink = &readBatches;
        readBatches.Flink->Blink = &readBatches;
        InitializeListHead(&disk->Queue.PostedReadBatches);
    }
    disk->Queue.PendingReadCount = 0;
    KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    if (!IsListEmpty(&disk->Queue.PendingWrites)) {
        writeRequests = disk->Queue.PendingWrites;
        writeRequests.Blink->Flink = &writeRequests;
        writeRequests.Flink->Blink = &writeRequests;
        InitializeListHead(&disk->Queue.PendingWrites);

        /* 摘除时在锁内落好最终状态并清 Queued：直接 ACK 或排水片段可能
           还在锁外使用请求。两个计数都只在本锁内增减，在这里读到的就是
           完整快照：都为 0 说明没有别的持有者，队列所有权引用可以直接完成
           SRB；否则这里只归还队列所有权引用，把完成留给最后一个拷贝或
           排水片段（完成条件在 settle.c / fill.c 的同一把锁下复查）。 */
        while (!IsListEmpty(&writeRequests)) {
            PYUME_WRITE_REQUEST request;

            request = CONTAINING_RECORD(
                RemoveHeadList(&writeRequests),
                YUME_WRITE_REQUEST,
                Link);
            request->FinalStatus = IoStatus;
            InterlockedExchange(&request->Queued, FALSE);
            if ((request->DirectCopiesPending == 0) &&
                (request->DrainFragments == 0)) {
                InsertTailList(&writeRequestsToComplete, &request->Link);
            } else {
                InsertTailList(&writeRequestsToRelease, &request->Link);
            }
        }
    }
    if (CompletePostedBatches) {
        DiskDetachWriteBatchesLocked(
            &disk->Queue.PostedWriteBatches,
            &writeBatches);
    }
    disk->Queue.PendingWriteCount = 0;
    disk->Queue.WriteSlotPayloadBytes = 0;
    /* 整个 target 的写被摘走：等排空的一方（flush worker）可能正等在这些
       写离开队列的信号上，这里补一次。 */
    DiskSignalFlushProgress(extension);
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    KeReleaseSpinLock(&disk->InstanceLock, instanceIrql);

    while (!IsListEmpty(&readRequests)) {
        PYUME_READ_REQUEST request;

        request = CONTAINING_RECORD(RemoveHeadList(&readRequests), YUME_READ_REQUEST, Link);
        DiskCompleteReadRequest(DeviceExtension, request, IoStatus);
    }

    while (!IsListEmpty(&readBatches)) {
        PYUME_READ_BATCH batch;
        PYUMEDISK_READ_BATCH_RESULT result;
        NTSTATUS resultStatus;

        batch = CONTAINING_RECORD(RemoveHeadList(&readBatches), YUME_READ_BATCH, Link);
        /* 结果头写在应用输出缓冲里：直连端点上那是提交进程的用户地址，
           失效按缓冲错误完成，不让缺页进蓝屏。 */
        resultStatus = IoStatus;
        result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;
        __try {
            result->EventCount = batch->NextSlot;
            result->PendingReadCount = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resultStatus = STATUS_INVALID_USER_BUFFER;
        }
        DiskCompleteSlot(DeviceExtension, &batch->Owner, resultStatus);
        DiskFree(batch);
    }

    while (!IsListEmpty(&writeRequestsToComplete)) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(
            RemoveHeadList(&writeRequestsToComplete),
            YUME_WRITE_REQUEST,
            Link);
        /* 摘除时两个计数都为 0，且请求已离开 PendingWrites：不会有新的
           拷贝或排水片段再出现，由这里按上面写好的 FinalStatus 完成 SRB
           并归还队列所有权引用。 */
        DiskCompleteWriteRequest(DeviceExtension, request);
    }

    while (!IsListEmpty(&writeRequestsToRelease)) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(
            RemoveHeadList(&writeRequestsToRelease),
            YUME_WRITE_REQUEST,
            Link);
        /* 仍有拷贝或排水片段持有引用且尚未落地：只归还队列所有权引用，
           最后一个持有者在各自的锁内复查“已离开队列且两个计数归零”后
           完成 SRB。Completed 挡住任何重复完成。 */
        DiskReleaseWriteRequest(request);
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
        NULL,
        TRUE);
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
        EventRecord,
        TRUE);
}

/* cleanup 的 SRB 结算：只完成 PendingReads / PendingWrites 里的 SRB 和挂起
   的 event slot。posted 读/写批是 slot owner，由调用者随后调用的
   DiskFreeQueuedState -> DiskDetachPostedBatchesLocked 负责；两边都在队列
   锁内摘链，谁摘到谁完成，不会重复。 */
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
        DiskCompleteTargetPendingInternal(
            DeviceExtension,
            index,
            0ull,
            Status,
            Status,
            NULL,
            FALSE);
    }
}

/* cleanup 在重置 target 状态前调用：把仍挂在投递表上的 posted 读/写批摘到
   调用者给的本地链表里。调用者必须持有 Disk->InstanceLock，并且
   ReadBatches / WriteBatches 已经初始化；本函数只摘链，不完成 owner（完成
   会进 KMDF，必须在锁外做）。

   读批没有锁外写 payload 的窗口：slot 事件在 ReadQueueLock 内写完，所以整批
   摘走。写批不同：排水线程在 WriteQueueLock 外写 payload，批对象仍归它所有
   （见 queue/write/batch/fill.c）。InFlight != 0 的批不能在这里完成或释放，
   只从投递表摘掉、把 Link 做成自环（排水随后的 RemoveEntryList 成为空操作）
   并置 CancelRequested；最后一个写完槽的排水线程按 STATUS_CANCELLED 完成它。
   InFlight == 0 的写批整批摘走，由调用者在锁外按取消完成。 */
VOID
DiskDetachPostedBatchesLocked(
    _Inout_ PYUME_DISK Disk,
    _Inout_ PLIST_ENTRY ReadBatches,
    _Inout_ PLIST_ENTRY WriteBatches
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Disk->Queue.ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&Disk->Queue.PostedReadBatches)) {
        *ReadBatches = Disk->Queue.PostedReadBatches;
        ReadBatches->Blink->Flink = ReadBatches;
        ReadBatches->Flink->Blink = ReadBatches;
        InitializeListHead(&Disk->Queue.PostedReadBatches);
    }
    KeReleaseSpinLock(&Disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    DiskDetachWriteBatchesLocked(
        &Disk->Queue.PostedWriteBatches,
        WriteBatches);
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);
}

/* 完成 DiskDetachPostedBatchesLocked 摘出的批。调用者不得持有 InstanceLock
   或任何队列锁：DiskCompleteSlot / DiskCompleteWriteBatch 会回调 KMDF。
   IRQL 跟随调用上下文（cleanup 在 DISPATCH，adapter 卸载在 PASSIVE）。 */
VOID
DiskCompleteDetachedPostedBatches(
    _In_ PVOID DeviceExtension,
    _Inout_ PLIST_ENTRY ReadBatches,
    _Inout_ PLIST_ENTRY WriteBatches,
    _In_ NTSTATUS Status
)
{
    while (!IsListEmpty(ReadBatches)) {
        PYUME_READ_BATCH batch;
        PYUMEDISK_READ_BATCH_RESULT result;
        NTSTATUS resultStatus;

        batch = CONTAINING_RECORD(RemoveHeadList(ReadBatches), YUME_READ_BATCH, Link);
        resultStatus = Status;
        result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)batch->ResultVa;
        __try {
            result->EventCount = batch->NextSlot;
            result->PendingReadCount = 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            resultStatus = STATUS_INVALID_USER_BUFFER;
        }
        DiskCompleteSlot(DeviceExtension, &batch->Owner, resultStatus);
        DiskFree(batch);
    }

    while (!IsListEmpty(WriteBatches)) {
        PYUME_WRITE_BATCH batch;

        batch = CONTAINING_RECORD(RemoveHeadList(WriteBatches), YUME_WRITE_BATCH, Link);
        DiskCompleteWriteBatch(
            DeviceExtension,
            batch,
            batch->NextSlot,
            0u,
            Status);
    }
}
