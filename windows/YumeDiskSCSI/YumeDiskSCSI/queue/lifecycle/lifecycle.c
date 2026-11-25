#include "lifecycle.h"

#include "..\\event\\event.h"
#include "..\\read\\read.h"
#include "..\\slot\\slot.h"
#include "..\\write\\write.h"
#include "..\\..\\core\\memory.h"
#include "..\\..\\media\\media.h"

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
    InterlockedExchange(&Disk->SystemConfirmed, 0);
    KeReleaseSpinLock(&Disk->EventSlot.Lock, oldIrql);

    KeAcquireSpinLock(&Disk->Queue.ReadQueueLock, &oldIrql);
    InitializeListHead(&Disk->Queue.PostedReadBatches);
    InitializeListHead(&Disk->Queue.PendingReads);
    Disk->Queue.PostedReadSlotCount = 0;
    Disk->Queue.PendingReadCount = 0;
    Disk->Queue.PendingReadIssuedCount = 0;
    Disk->Queue.LastReadGroup = 0;
    KeReleaseSpinLock(&Disk->Queue.ReadQueueLock, oldIrql);

    KeAcquireSpinLock(&Disk->Queue.WriteQueueLock, &oldIrql);
    InitializeListHead(&Disk->Queue.PostedWriteBatches);
    InitializeListHead(&Disk->Queue.PendingWrites);
    Disk->Queue.PostedWriteSlotCount = 0;
    Disk->Queue.PendingWriteCount = 0;
    Disk->Queue.WriteSlotPayloadBytes = 0;
    /* reset 的暂停计数必须随实例一起归零：否则一次中断的 abort 会让新实例
       永久拒绝直接写。abort 自身仍然成对 ++/--，这里只清残留。 */
    Disk->DirectWritePause = 0;
    InterlockedExchange(&Disk->EjectPending, 0);
    KeReleaseSpinLock(&Disk->Queue.WriteQueueLock, oldIrql);
}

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
        writeRequests = disk->Queue.PendingWrites;
        writeRequests.Blink->Flink = &writeRequests;
        writeRequests.Flink->Blink = &writeRequests;
        InitializeListHead(&disk->Queue.PendingWrites);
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
        request->FinalStatus = IoStatus;
        DiskCompleteWriteRequest(DeviceExtension, request);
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

VOID
DiskFreeQueuedState(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        KeAcquireSpinLock(&extension->Disk[index].InstanceLock, &oldIrql);
        DiskResetQueueTargetStateLocked(&extension->Disk[index]);
        KeReleaseSpinLock(&extension->Disk[index].InstanceLock, oldIrql);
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

VOID
DiskAbortTargetPending(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 ExpectedInstance,
    _In_ NTSTATUS Status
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

    /* 先暂停该盘的直写：直写在 WriteQueueLock 内复查暂停计数并插入媒体
       队列，所以持锁累加之后不会再有新的直接媒体请求进来，接着的摘除能
       看到 reset 之前接受的每一笔。计数而不是布尔值，并发 reset 会各自
       加一并各自减一。 */
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    disk->DirectWritePause++;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);

    DiskCancelQueuedMediaRequests(DeviceExtension, TargetId, ExpectedInstance, Status);
    DiskCompleteTargetPending(DeviceExtension, TargetId, ExpectedInstance, Status);

    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    disk->DirectWritePause--;
    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
}

VOID
DiskAbortAllPending(
    _In_ PVOID DeviceExtension,
    _In_ NTSTATUS Status
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskAbortTargetPending(DeviceExtension, index, 0ull, Status);
    }
}

/* Flush worker: SYNCHRONIZE CACHE / SRB_FUNCTION_FLUSH 要等该 target 已接收的
   写全部被应用 ack。HwStartIo 不能阻塞，所以请求排队，由常驻线程轮询
   排空水位后完成 SRB。 */

#define YUME_FLUSH_TIMEOUT_MS 30000u
#define YUME_FLUSH_POLL_MS 1u
/* 弹出路径：在途写排空最多等 5 秒，交付 StopPending 后再等 3 秒接管 ack。
   两段预算分开计，最坏 8 秒；classpnp 会重试失败的 STOP，用户感知可能更长。 */
#define YUME_STOP_DRAIN_TIMEOUT_MS 5000u
#define YUME_STOP_ACK_TIMEOUT_MS 3000u

static
BOOLEAN
DiskTargetDrainedToWatermark(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    PYUME_DISK disk;
    KIRQL oldIrql;
    KIRQL mediaIrql;
    PLIST_ENTRY entry;
    BOOLEAN drained;

    if (TargetId >= Extension->MaxTargets) {
        return TRUE;
    }

    /* 只等编号不大于水位的写：水位之后到达的写属于下一次 flush，不能把它
       算进本次排空，否则持续写入会让 SYNCHRONIZE CACHE 永远等下去。
       批量写用 EventId，直接媒体写用 DirectSeq，两者来自同一个单调计数器。
       直写序号在写队列锁内和插入媒体队列一起完成，所以序号不大于水位的
       直写在这里一定能被看到。worker 对队头只标记 Started、拷贝完才摘除，
       正在拷贝的那一笔也还留在队列里。锁顺序固定为
       WriteQueueLock -> Media.QueueLock。 */
    drained = TRUE;
    disk = &Extension->Disk[TargetId];
    KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
    for (entry = disk->Queue.PendingWrites.Flink;
         entry != &disk->Queue.PendingWrites;
         entry = entry->Flink) {
        PYUME_WRITE_REQUEST request;

        request = CONTAINING_RECORD(entry, YUME_WRITE_REQUEST, Link);
        if (request->EventId <= WatermarkEventId) {
            drained = FALSE;
            break;
        }
    }

    if (drained) {
        KeAcquireSpinLock(&disk->Media.QueueLock, &mediaIrql);
        for (entry = disk->Media.Queue.Flink;
             entry != &disk->Media.Queue;
             entry = entry->Flink) {
            PYUME_MEDIA_REQUEST request;

            request = CONTAINING_RECORD(entry, YUME_MEDIA_REQUEST, Link);
            if (request->Write && request->DirectSeq <= WatermarkEventId) {
                drained = FALSE;
                break;
            }
        }
        KeReleaseSpinLock(&disk->Media.QueueLock, mediaIrql);
    }

    KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    return drained;
}

static
BOOLEAN
DiskFlushTargetDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId
)
{
    ULONG index;

    if (TargetId != YUME_FLUSH_ALL_TARGETS) {
        return DiskTargetDrainedToWatermark(Extension, TargetId, WatermarkEventId);
    }

    for (index = 0; index < Extension->MaxTargets; ++index) {
        if (!DiskTargetDrainedToWatermark(Extension, index, WatermarkEventId)) {
            return FALSE;
        }
    }

    return TRUE;
}

static
BOOLEAN
DiskWaitFlushDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId,
    _In_ ULONG TimeoutMs
)
{
    LARGE_INTEGER interval;
    ULONG waitedMs;

    interval.QuadPart = -(LONGLONG)YUME_FLUSH_POLL_MS * 10000;
    waitedMs = 0;
    while (!DiskFlushTargetDrained(Extension, TargetId, WatermarkEventId)) {
        if (InterlockedCompareExchange(&Extension->FlushStop, 1, 1) == 1) {
            return FALSE;
        }
        if (waitedMs >= TimeoutMs) {
            return FALSE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        waitedMs += YUME_FLUSH_POLL_MS;
    }

    return TRUE;
}

/* 弹出 SRB 的第二段等待：先在途写排空（DiskWaitFlushDrained），
   再交付 StopPending 让应用把 staging 接管到自己的缓冲，等它回
   AdoptStagingAck。3 秒内没有 ack 或 ack 报错都按弹出失败处理：
   撤掉还没交付的事件，设备保留，应用状态不变。每次等待取一个新的
   attempt 写进 StopPending 的 Flags，ack 在 Reserved 里回显；只有编号
   一致才接受，上一次超时后才到的 ack 不会落进新的等待窗口。事件、撤事件
   都用入队时的实例号复查，target 复用后旧实例的等待不会碰新盘。 */
static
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
