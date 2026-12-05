#include "job.h"

#include "memory.h"
#include "..\\media\\media.h"
#include "..\\queue\\lifecycle\\lifecycle.h"

/* 生命周期作业槽：每 adapter 一个 PASSIVE worker，串行执行 Create / Remove /
   RemoveAll。SRB 作业由 worker 持有 SRB，执行完填 message 并
   RequestComplete；提交方只入队就返回。

   状态机（每个 target 一个 State，见 defs.h）：
       Empty --Create--> Creating --成功--> Ready
                          |--失败回滚--> Empty
       Ready --Remove--> Removing --结算完成--> Empty
   系统移除（Abandoned）留给 PnP 接线。 */

/* SRB 里的 message：SRB_IO_CONTROL 紧跟着 YUMEDISK_MESSAGE。SRB 在作业
   执行期间一直由 miniport 持有，所以执行时直接读，不做副本。 */
static
PYUMEDISK_MESSAGE
DiskJobMessage(
    _In_ const PYUME_JOB Job
)
{
    PSRB_IO_CONTROL srbIoControl;

    srbIoControl = (PSRB_IO_CONTROL)Job->Srb->DataBuffer;
    return (PYUMEDISK_MESSAGE)(srbIoControl + 1);
}

/* 完成一个 SRB 作业：先填 message 状态，再按既有 IOCTL 语义完成 SRB。
   这两步只写 SRB 及其数据缓冲，不依赖提交时的线程上下文；slot/event 完成
   路径（DiskCompleteSlot）已经在 worker/DPC 上下文里这么做。 */
static
VOID
DiskCompleteJobSrb(
    _In_ PYUME_JOB Job
)
{
    PSTORAGE_REQUEST_BLOCK srb;
    PSRB_IO_CONTROL srbIoControl;
    PYUMEDISK_MESSAGE message;

    srb = Job->Srb;
    srbIoControl = (PSRB_IO_CONTROL)srb->DataBuffer;
    message = (PYUMEDISK_MESSAGE)(srbIoControl + 1);

    DiskInitMessageStatus(message, message->Header.Command, Job->Status, 0);
    DiskCompleteIoctlSrb(srb, srbIoControl, Job->Status, message->Header.Size);
    StorPortNotification(RequestComplete, Job->Extension, srb);
}

/* 作业完成后的所有权处理：
   - SRB 作业归 worker：完成 SRB 后释放；
   - 非 SRB 作业归提交方：只写 Status/置 Done，不释放（提交方醒来后读
     Status 并自行释放）；
   - 两者都没有时（不应该出现）直接释放。 */
static
VOID
DiskCompleteJob(
    _Inout_ PYUME_JOB Job
)
{
    if (Job->Srb != NULL) {
        DiskCompleteJobSrb(Job);
        DiskFree(Job);
        return;
    }

    if (Job->Done != NULL) {
        KeSetEvent(Job->Done, IO_NO_INCREMENT, FALSE);
        return;
    }

    DiskFree(Job);
}

static
VOID
DiskSetTargetState(
    _Inout_ PYUME_DISK Disk,
    _In_ LONG State
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Disk->InstanceLock, &oldIrql);
    InterlockedExchange(&Disk->State, State);
    KeReleaseSpinLock(&Disk->InstanceLock, oldIrql);
}

/* 拆除完成后的状态回收：只有还是同一实例、且仍停在 Removing 时才回到
   Empty。target 在结算期间被复用时，新实例的状态不被旧作业改写。 */
static
VOID
DiskRetireTargetState(
    _Inout_ PYUME_DISK Disk,
    _In_ UINT64 Instance
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Disk->InstanceLock, &oldIrql);
    if (DiskInstanceIsCurrent(Disk, Instance) &&
        Disk->State == YumeTargetRemoving) {
        InterlockedExchange(&Disk->State, YumeTargetEmpty);
    }
    KeReleaseSpinLock(&Disk->InstanceLock, oldIrql);
}

static
NTSTATUS
DiskExecuteCreateJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job
)
{
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CREATE_DISK request;
    PYUME_DISK disk;
    UINT64 diskSize;
    PVOID mediaBase;
    PVOID mediaSection;
    UINT32 targetId;
    SIZE_T mediaSize;
    NTSTATUS status;
    LONG previousState;
    KIRQL oldIrql;

    /* target 和 section 在执行时从 SRB 的 message 取：提交时的快照不参与
       执行。 */
    message = DiskJobMessage(Job);
    request = (PYUMEDISK_CREATE_DISK)message->Payload;
    targetId = request->TargetId;
    mediaSection = (PVOID)(ULONG_PTR)request->MediaSection;
    disk = &Extension->Disk[targetId];

    /* 状态检查和 Empty->Creating 在同一把锁内完成：作业串行执行，走到这里
       时 target 只可能是 Empty（正常）或 Ready（重复建盘）。 */
    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    previousState = disk->State;
    if (previousState != YumeTargetEmpty) {
        KeReleaseSpinLock(&disk->InstanceLock, oldIrql);
        return (previousState == YumeTargetReady)
            ? STATUS_OBJECT_NAME_COLLISION
            : STATUS_DEVICE_NOT_READY;
    }
    InterlockedExchange(&disk->State, YumeTargetCreating);
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

    /* 复用 target：旧视图只摘不释放，等 rundown 和 unmap 由该盘的 PASSIVE
       release work item 完成；新视图随后映射。作业本身就在 PASSIVE。 */
    DiskQueueDetachedStorage(
        Extension,
        disk,
        DiskDetachDiskStorage(disk));
    diskSize = request->SectorCount * request->SectorSize;

    mediaBase = NULL;
    mediaSize = 0;
    if (mediaSection != NULL) {
        mediaSize = (SIZE_T)diskSize;
        status = MmMapViewInSystemSpace(
            mediaSection,
            &mediaBase,
            &mediaSize);
        if (!NT_SUCCESS(status)) {
            DiskSetTargetState(disk, YumeTargetEmpty);
            return status;
        }
        if ((UINT64)mediaSize < diskSize) {
            /* 映射成功但容量不够：新视图还没挂进 MediaBase，直接交给 PASSIVE
               释放链，状态回滚到 Empty。 */
            DiskQueueDetachedStorage(Extension, disk, mediaBase);
            DiskSetTargetState(disk, YumeTargetEmpty);
            return STATUS_INVALID_PARAMETER;
        }

        /* The view stays pageable for every media, file or memory. All direct
           SRBs are copied by the PASSIVE_LEVEL media worker, so create never
           locks the whole image. */
    }

    /* 直写 worker 按需启动。放在实例号递增之前：上一个实例遗留的直写请求
       会在 MediaBase 还是 NULL 时被 worker 处理掉，不会落到新盘上。 */
    if (mediaBase != NULL) {
        DiskStartMediaWorker(Extension, targetId);
    }

    /* 递增实例号并清空旧实例的队列/latch；此后旧实例的异步结算看到实例号
       已变，不会改动这里的新盘。 */
    DiskBeginTargetInstance(Extension, targetId);

    disk->SectorSize = request->SectorSize;
    disk->ReadSplitBytes = request->ReadSplitBytes;
    disk->SectorCount = request->SectorCount;
    disk->Size = diskSize;
    disk->ReadOnly = request->ReadOnly != 0u ? TRUE : FALSE;
    KeAcquireSpinLock(&disk->BufferLock, &oldIrql);
    disk->MediaBase = mediaBase;
    /* The direct path bounds requests by what is actually locked, not by the
       page-aligned size of the mapped view. */
    disk->MediaSize = (mediaBase != NULL) ? diskSize : 0;
    KeReleaseSpinLock(&disk->BufferLock, oldIrql);

    /* 可见性在 InstanceLock 内切换：读写入口要么看到 Creating，要么看到
       完整可见的 Ready。 */
    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    InterlockedExchange(&disk->State, YumeTargetReady);
    disk->Configured = TRUE;
    disk->PendingDataChangedUa = FALSE;
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

    StorPortNotification(BusChangeDetected, Extension, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskExecuteRemoveJob(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_JOB Job
)
{
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_REMOVE_DISK request;
    PYUME_DISK disk;
    UINT32 targetId;
    UINT64 instance;

    message = DiskJobMessage(Job);
    request = (PYUMEDISK_REMOVE_DISK)message->Payload;
    targetId = request->TargetId;
    disk = &Extension->Disk[targetId];

    /* 先取实例号再拆除：结算只摘除这个实例的请求，target 在结算期间被
       复用也不会动到新盘的队列。 */
    instance = DiskSnapshotInstance(disk);
    if (!DiskDeactivateTarget(Extension, targetId)) {
        return STATUS_NOT_FOUND;
    }
    DiskCompleteTargetPending(
        Extension,
        targetId,
        instance,
        STATUS_DEVICE_NOT_CONNECTED);

    DiskRetireTargetState(disk, instance);
    StorPortNotification(BusChangeDetected, Extension, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskExecuteRemoveAllJob(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ PYUME_JOB Job
)
{
    PYUMEDISK_MESSAGE message;
    ULONG index;
    BOOLEAN closeSession;
    UINT64 instances[YUMEDISK_MAX_TARGETS];

    message = DiskJobMessage(Job);
    closeSession = ((message->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0);

    /* Snapshot each target instance before it is deactivated. 作业串行执行，
       Create 不会和这次清扫交错；快照仍然保留，作为旧实例结算的边界。 */
    RtlZeroMemory(instances, sizeof(instances));
    for (index = 0; index < Extension->MaxTargets; ++index) {
        instances[index] = DiskSnapshotInstance(&Extension->Disk[index]);
    }
    for (index = YUMEDISK_MIN_TARGET_ID; index <= YUMEDISK_MAX_USABLE_TARGET_ID; ++index) {
        (VOID)DiskDeactivateTarget(Extension, index);
    }

    /* 先完成 pending SRB 和事件槽，再由 DiskFreeQueuedState 摘除并完成
       posted 读/写批。关闭会话时两者都用取消状态，KMDF 收到后按既有逻辑
       完成对应的 WDFREQUEST。每个 target 都带自己的实例快照。 */
    for (index = 0; index < Extension->MaxTargets; ++index) {
        DiskCompleteTargetPending(
            Extension,
            index,
            instances[index],
            closeSession ? STATUS_CANCELLED : STATUS_DEVICE_NOT_CONNECTED);
    }
    DiskFreeQueuedStateForInstances(
        Extension,
        instances,
        closeSession ? STATUS_CANCELLED : STATUS_DEVICE_NOT_CONNECTED);

    /* 被摘下的 target 回到 Empty，之后可以复用；本来就是 Empty 的不动。 */
    for (index = 0; index < Extension->MaxTargets; ++index) {
        DiskRetireTargetState(&Extension->Disk[index], instances[index]);
    }

    StorPortNotification(BusChangeDetected, Extension, 0);
    return STATUS_SUCCESS;
}

/* 系统移除的实际结算：完成这个实例的在途 I/O 并交付 TargetRemoved。
   不摘媒体视图、不改 target 状态——系统移除是"请应用放手"，盘本身还在驱动
   里，等应用卸载完再由宿主的 RemoveDisk 走正常拆除。

   PnP 移除通知不带实例号，所以“它属于哪一代实例”只能由 SystemConfirmed
   这条契约决定：CreateDisk 在 InstanceLock 内清 0，第一次 INQUIRY / PnP
   start 在同一个锁内置 1。这里也在同一把锁内把实例号和判定一起取快照，
   之后的结算按这个实例号复查；若 target 在此期间被复用，结算路径会看到
   实例号已变而不动新盘。 */
VOID
DiskSettleSystemRemove(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId
)
{
    PYUME_DISK disk;
    UINT64 instance;
    BOOLEAN settle;
    KIRQL oldIrql;
    YUMEDISK_DISK_EVENT eventRecord;

    if (TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(TargetId)) {
        return;
    }

    disk = &Extension->Disk[TargetId];

    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    instance = DiskSnapshotInstance(disk);
    settle = disk->Configured &&
        (disk->State == YumeTargetReady) &&
        (InterlockedCompareExchange(&disk->SystemConfirmed, 0, 0) != 0);
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

    /* 新实例还没被系统枚举过（SystemConfirmed == 0）：这条系统移除只能属于
       上一个实例，跳过结算和事件，避免清掉新盘的在途 I/O。 */
    if (!settle) {
        return;
    }

    RtlZeroMemory(&eventRecord, sizeof(eventRecord));
    eventRecord.EventKind = YumeDiskDiskEventTargetRemoved;
    DiskCompleteTargetPendingWithEvent(
        Extension,
        TargetId,
        instance,
        STATUS_DEVICE_DOES_NOT_EXIST,
        &eventRecord);
}

/* 这个 target 上有没有排着或正在跑的生命周期作业。PnP 移除用它决定是就地
   结算还是返回 BUSY 让端口驱动重试。
   “在跑”必须单独看：worker 在执行前就把作业出队了，只扫 JobList 会让
   SystemRemove / RemoveAll 执行期间看起来是空闲的。RunningJobKind 和出队
   在同一把 JobLock 内写，这里也在同一把锁内读，所以“已出队”不再等于
   “已结束”。RemoveAll 在完成之前覆盖所有 target，包括它还没处理到的。 */
BOOLEAN
DiskJobSlotBusy(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId
)
{
    PLIST_ENTRY entry;
    KIRQL oldIrql;
    LONG state;
    BOOLEAN busy;

    if (TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(TargetId)) {
        return TRUE;
    }

    state = InterlockedCompareExchange(&Extension->Disk[TargetId].State, 0, 0);
    if ((state != YumeTargetReady) && (state != YumeTargetEmpty)) {
        return TRUE;
    }

    busy = FALSE;
    KeAcquireSpinLock(&Extension->JobLock, &oldIrql);
    if (Extension->RunningJobKind != YUME_JOB_NONE &&
        ((Extension->RunningJobKind == YumeJobRemoveAll) ||
         (Extension->RunningJobTarget == (LONG)TargetId))) {
        busy = TRUE;
    }
    for (entry = Extension->JobList.Flink;
         !busy && entry != &Extension->JobList;
         entry = entry->Flink) {
        PYUME_JOB job;

        job = CONTAINING_RECORD(entry, YUME_JOB, Link);
        if ((job->TargetId == TargetId) || (job->Kind == YumeJobRemoveAll)) {
            busy = TRUE;
        }
    }
    KeReleaseSpinLock(&Extension->JobLock, oldIrql);

    return busy;
}

static
NTSTATUS
DiskExecuteSystemRemoveJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job
)
{
    DiskSettleSystemRemove(Extension, Job->TargetId);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskExecuteJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job
)
{
    /* Create/Remove/RemoveAll 的参数来自 SRB 的 message；没有 SRB 的作业
       只能走 SystemRemove（它的参数是 Event）。 */
    if (Job->Srb == NULL && Job->Kind != YumeJobSystemRemove) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    switch (Job->Kind) {
    case YumeJobCreate:
        return DiskExecuteCreateJob(Extension, Job);
    case YumeJobRemove:
        return DiskExecuteRemoveJob(Extension, Job);
    case YumeJobRemoveAll:
        return DiskExecuteRemoveAllJob(Extension, Job);
    case YumeJobSystemRemove:
        return DiskExecuteSystemRemoveJob(Extension, Job);
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static
VOID
DiskJobThread(
    _In_ PVOID Context
)
{
    PDEVICE_CONTEXT extension;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)Context;
    for (;;) {
        PLIST_ENTRY entry;
        PYUME_JOB job;

        KeWaitForSingleObject(
            &extension->JobEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        if (InterlockedCompareExchange(&extension->JobStop, 1, 1) == 1) {
            break;
        }

        /* 一次取一个作业，串行执行。队列取空时在同一把锁内重置事件：
           提交方的 SetEvent 在锁外，重置最多带来一次多余唤醒，不会丢掉
           已经入队的作业。 */
        KeAcquireSpinLock(&extension->JobLock, &oldIrql);
        if (IsListEmpty(&extension->JobList)) {
            KeResetEvent(&extension->JobEvent);
            KeReleaseSpinLock(&extension->JobLock, oldIrql);
            continue;
        }
        entry = RemoveHeadList(&extension->JobList);
        extension->JobCount--;
        if (IsListEmpty(&extension->JobList)) {
            KeResetEvent(&extension->JobEvent);
        }
        /* 出队即登记“在跑”：DiskJobSlotBusy 在同一把锁内读取它，作业从
           出队到执行完之间仍然算忙（SystemRemove / RemoveAll 执行期间
           State 还是 Ready，光靠状态挡不住）。 */
        job = CONTAINING_RECORD(entry, YUME_JOB, Link);
        extension->RunningJobKind = (LONG)job->Kind;
        extension->RunningJobTarget = (LONG)job->TargetId;
        KeReleaseSpinLock(&extension->JobLock, oldIrql);

        job->Status = DiskExecuteJob(extension, job);

        KeAcquireSpinLock(&extension->JobLock, &oldIrql);
        extension->RunningJobKind = YUME_JOB_NONE;
        extension->RunningJobTarget = 0;
        KeReleaseSpinLock(&extension->JobLock, oldIrql);

        DiskCompleteJob(job);
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static
VOID
DiskCancelJobs(
    _In_ PDEVICE_CONTEXT Extension
)
{
    LIST_ENTRY local;
    KIRQL oldIrql;

    InitializeListHead(&local);
    KeAcquireSpinLock(&Extension->JobLock, &oldIrql);
    while (!IsListEmpty(&Extension->JobList)) {
        InsertTailList(&local, RemoveHeadList(&Extension->JobList));
    }
    Extension->JobCount = 0;
    KeReleaseSpinLock(&Extension->JobLock, oldIrql);

    /* 排队中的 SRB 作业必须在这里完成：提交方已经返回，KMDF 在等这笔
       IOCTL；只置 Done 会让它永远等不到。作业归 worker，完成后释放。 */
    while (!IsListEmpty(&local)) {
        PYUME_JOB job;

        job = CONTAINING_RECORD(RemoveHeadList(&local), YUME_JOB, Link);
        job->Status = STATUS_CANCELLED;
        DiskCompleteJob(job);
    }
}

VOID
DiskInitializeJobWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    NTSTATUS status;

    KeInitializeSpinLock(&Extension->JobLock);
    InitializeListHead(&Extension->JobList);
    Extension->JobCount = 0;
    Extension->RunningJobKind = YUME_JOB_NONE;
    Extension->RunningJobTarget = 0;
    KeInitializeEvent(&Extension->JobEvent, NotificationEvent, FALSE);
    Extension->JobStop = 0;
    Extension->JobThreadHandle = NULL;
    Extension->JobThreadObject = NULL;

    status = PsCreateSystemThread(
        &Extension->JobThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        DiskJobThread,
        Extension);
    if (!NT_SUCCESS(status)) {
        Extension->JobThreadHandle = NULL;
        return;
    }

    (VOID)ObReferenceObjectByHandle(
        Extension->JobThreadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        KernelMode,
        &Extension->JobThreadObject,
        NULL);
}

VOID
DiskShutdownJobWorker(
    _In_ PDEVICE_CONTEXT Extension
)
{
    /* 边界（C2，接受）：这里等的是驱动自己的 worker，join 本身有界；但
       作业执行体（RemoveAll → DiskCompleteDetachedPostedBatches）会回调进
       KMDF，那条链在驱动之外。卸载路径接受“最坏情况被一次外部回调拖住”，
       不为它加超时去猜 KMDF 会不会返回。 */
    InterlockedExchange(&Extension->JobStop, 1);
    KeSetEvent(&Extension->JobEvent, IO_NO_INCREMENT, FALSE);

    if (Extension->JobThreadObject != NULL) {
        KeWaitForSingleObject(
            Extension->JobThreadObject,
            Executive,
            KernelMode,
            FALSE,
            NULL);
        ObDereferenceObject(Extension->JobThreadObject);
        Extension->JobThreadObject = NULL;
    }

    if (Extension->JobThreadHandle != NULL) {
        ZwClose(Extension->JobThreadHandle);
        Extension->JobThreadHandle = NULL;
    }

    /* worker 已经退出，队列里剩下的作业不会再执行：以取消完成，提交方
       从自己的 Done 上醒来。 */
    DiskCancelJobs(Extension);
}

NTSTATUS
DiskSubmitJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Extension->JobLock, &oldIrql);
    if (Extension->JobStop != 0) {
        KeReleaseSpinLock(&Extension->JobLock, oldIrql);
        return STATUS_DELETE_PENDING;
    }
    if (Extension->JobThreadObject == NULL) {
        KeReleaseSpinLock(&Extension->JobLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Extension->JobCount >= YUME_JOB_MAX_QUEUE_DEPTH) {
        KeReleaseSpinLock(&Extension->JobLock, oldIrql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    InsertTailList(&Extension->JobList, &Job->Link);
    Extension->JobCount++;
    KeReleaseSpinLock(&Extension->JobLock, oldIrql);

    KeSetEvent(&Extension->JobEvent, IO_NO_INCREMENT, FALSE);

    /* 提交方不等待；SRB 作业由 worker 完成，非 SRB 调用方自己等 Done。
       返回 STATUS_PENDING 表示作业已交给 worker。 */
    return STATUS_PENDING;
}

NTSTATUS
DiskSubmitSystemRemove(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UINT32 TargetId,
    _In_ PKEVENT Done,
    _Out_opt_ PYUME_JOB* OutJob
)
{
    PYUME_JOB job;
    NTSTATUS status;

    if (OutJob != NULL) {
        *OutJob = NULL;
    }

    if (TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    job = (PYUME_JOB)DiskAlloc(sizeof(*job));
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YumeJobSystemRemove;
    job->TargetId = TargetId;
    job->Extension = Extension;
    job->Done = Done;
    job->Status = STATUS_PENDING;

    status = DiskSubmitJob(Extension, job);
    if (status != STATUS_PENDING) {
        /* 没有入队：作业归调用方，由它按自己的方式收尾（SRB 自己完成）。 */
        DiskFree(job);
        return status;
    }

    /* 作业归提交方：它等 Done、读 Status、然后自己释放。 */
    if (OutJob != NULL) {
        *OutJob = job;
    }

    return STATUS_PENDING;
}
