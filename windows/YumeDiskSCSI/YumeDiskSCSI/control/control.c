#include "control.h"

#include "..\media\media.h"
#include "..\queue\read\batch.h"
#include "..\queue\write\write.h"

static
NTSTATUS
DiskHandleQueryScsiInfo(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_SCSI_INFO info;
    KIRQL oldIrql;

    if (Message->Header.Size < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_SCSI_INFO)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    info = (PYUMEDISK_SCSI_INFO)Message->Payload;
    RtlZeroMemory(info, sizeof(*info));
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;
    RtlCopyMemory(info->AdapterSignature, YUMEDISK_MINIPORT_SIGNATURE, sizeof(info->AdapterSignature));

    DiskInitMessageStatus(Message, YumeDiskCommandQueryScsiInfo, STATUS_SUCCESS, sizeof(YUMEDISK_SCSI_INFO));
    KeAcquireSpinLock(&Extension->SessionLock, &oldIrql);
    if (Extension->CurrentSessionId != 0) {
        Message->Header.SessionId = Extension->CurrentSessionId;
    }
    KeReleaseSpinLock(&Extension->SessionLock, oldIrql);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskHandleNotifyDataChanged(
    _In_ PVOID DeviceExtension,
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    UCHAR targetId;
    PYUME_DISK disk;

    if (Message->Header.PayloadLength != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Message->Header.TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    targetId = (UCHAR)Message->Header.TargetId;
    if (!DiskIsTargetVisible(Extension, targetId)) {
        return STATUS_NOT_FOUND;
    }

    disk = &Extension->Disk[targetId];
    if (DiskTryMarkPendingDataChangedUa(disk)) {
        (VOID)DiskNotifyTargetMediaStatus(DeviceExtension, targetId);
    }

    DiskInitMessageStatus(Message, YumeDiskCommandNotifyDataChanged, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

/* 应用回 AdoptStagingAck：唤醒正在等接管的弹出 SRB。
   Reserved 回显 StopPending 的 Flags（attempt）：只有与当前等待的编号一致
   才接受，上一次弹出超时后才到的 ack 不会落进新一次的 3 秒窗口。没有等待者
   或编号不一致时返回 STATUS_INVALID_PARAMETER，让宿主知道这次 ack 没有
   落进当前窗口，同时不改变磁盘状态；下一次 DiskWaitStopAck 会取新编号并
   先清掉事件和状态。ack 本身不带实例号，等待方在唤醒后用入队时保存的
   实例号复查 target 是否已被复用，旧实例的等待不会去清新实例的
   EjectPending。 */
static
NTSTATUS
DiskHandleAdoptStagingAck(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_ADOPT_STAGING_ACK ack;
    PYUME_DISK disk;
    ULONG targetId;
    KIRQL oldIrql;
    BOOLEAN accepted = FALSE;

    if (Message->Header.PayloadLength < sizeof(YUMEDISK_ADOPT_STAGING_ACK)) {
        return STATUS_INVALID_PARAMETER;
    }

    targetId = Message->Header.TargetId;
    if (targetId >= Extension->MaxTargets || !DiskIsUsableTargetId(targetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    ack = (PYUMEDISK_ADOPT_STAGING_ACK)Message->Payload;
    disk = &Extension->Disk[targetId];
    KeAcquireSpinLock(&disk->EventSlot.Lock, &oldIrql);
    if (disk->StopAckWaiting != 0 &&
        (UINT32)disk->StopAttempt == ack->Reserved) {
        InterlockedExchange(&disk->AdoptAckStatus, ack->Status);
        KeSetEvent(&disk->AdoptAckEvent, IO_NO_INCREMENT, FALSE);
        accepted = TRUE;
    }
    KeReleaseSpinLock(&disk->EventSlot.Lock, oldIrql);

    if (!accepted) {
        return STATUS_INVALID_PARAMETER;
    }

    DiskInitMessageStatus(Message, YumeDiskCommandAdoptStagingAck, STATUS_SUCCESS, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskHandleCreateDisk(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_CREATE_DISK request;
    PYUME_DISK disk;
    UINT64 diskSize;
    PVOID mediaBase;
    SIZE_T mediaSize;
    NTSTATUS status;
    KIRQL oldIrql;

    if (Message->Header.PayloadLength < sizeof(YUMEDISK_CREATE_DISK)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_CREATE_DISK)Message->Payload;
    if (request->TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(request->TargetId) ||
        request->SectorSize == 0 ||
        request->SectorCount == 0 ||
        ((request->ReadSplitBytes != 0u) &&
         ((request->ReadSplitBytes < request->SectorSize) ||
          ((request->ReadSplitBytes % request->SectorSize) != 0u))) ||
        request->SectorCount > (MAXULONGLONG / request->SectorSize)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &Extension->Disk[request->TargetId];

    /* 复用 target 前先拿生命周期栅栏：旧的系统移除/宿主 RemoveDisk 还在
       结算时直接返回 BUSY，不在这里等待（HwStartIo 不能阻塞）。 */
    if (!DiskTryAcquireTargetLifecycle(disk)) {
        return STATUS_DEVICE_BUSY;
    }

    if (disk->Present) {
        DiskReleaseTargetLifecycle(disk);
        return STATUS_OBJECT_NAME_COLLISION;
    }

    /* 复用 target：旧视图只摘不释放。CreateDisk 可能跑在 HwStartIo 的
       DISPATCH，等 rundown 和 unmap 由该盘的 PASSIVE release work item
       完成；新视图随后映射。 */
    DiskQueueDetachedStorage(
        Extension,
        disk,
        DiskDetachDiskStorage(disk));
    diskSize = request->SectorCount * request->SectorSize;

    mediaBase = NULL;
    mediaSize = 0;
    if (request->MediaSection != 0ull) {
        mediaSize = (SIZE_T)diskSize;
        status = MmMapViewInSystemSpace(
            (PVOID)(ULONG_PTR)request->MediaSection,
            &mediaBase,
            &mediaSize);
        if (!NT_SUCCESS(status)) {
            DiskReleaseTargetLifecycle(disk);
            return status;
        }
        if ((UINT64)mediaSize < diskSize) {
            /* 映射成功但容量不够。CreateDisk 可能在 DISPATCH，不能在这里
               unmap：把这个还没挂进 MediaBase 的新视图直接交给 PASSIVE
               释放链。 */
            DiskQueueDetachedStorage(Extension, disk, mediaBase);
            DiskReleaseTargetLifecycle(disk);
            return STATUS_INVALID_PARAMETER;
        }

        /* The view stays pageable for every media, file or memory. All direct
           SRBs are copied by the PASSIVE_LEVEL media worker, so create never
           locks the whole image. */
    }

    /* 直写 worker 按需启动：建盘拿到 section 视图后由 work item 在
       PASSIVE_LEVEL 建线程（CreateDisk 可能跑在 HwStartIo 的
       DISPATCH_LEVEL）。放在实例号递增之前：上一个实例遗留的直写请求会在
       MediaBase 还是 NULL 时被 worker 处理掉，不会落到新盘上。 */
    if (mediaBase != NULL) {
        DiskStartMediaWorker(DeviceExtension, request->TargetId);
    }

    /* 递增实例号并清空旧实例的队列/latch；此后旧实例的异步结算看到实例号
       已变，不会改动这里的新盘。 */
    DiskBeginTargetInstance(Extension, request->TargetId);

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

    /* 可见性和 Removing 在 InstanceLock 内一起切换：读写入口要么看到旧
       实例已拆除，要么看到新实例完整可见。 */
    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    InterlockedExchange(&disk->Removing, FALSE);
    disk->Configured = TRUE;
    disk->Present = TRUE;
    disk->PendingDataChangedUa = FALSE;
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

    DiskReleaseTargetLifecycle(disk);

    DiskInitMessageStatus(Message, YumeDiskCommandCreateDisk, STATUS_SUCCESS, 0);
    StorPortNotification(BusChangeDetected, DeviceExtension, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskHandleRemoveDisk(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_REMOVE_DISK request;
    PYUME_DISK disk;
    UINT64 instance;

    if (Message->Header.PayloadLength < sizeof(YUMEDISK_REMOVE_DISK)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_REMOVE_DISK)Message->Payload;
    if (request->TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(request->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    disk = &Extension->Disk[request->TargetId];
    /* 和 CreateDisk 复用 target 互斥；拿不到说明建盘正在进行。 */
    if (!DiskTryAcquireTargetLifecycle(disk)) {
        return STATUS_DEVICE_BUSY;
    }

    /* 先取实例号再拆除：结算只摘除这个实例的请求，target 在结算期间被
       复用也不会动到新盘的队列。 */
    instance = DiskSnapshotInstance(disk);
    if (!DiskDeactivateTarget(Extension, request->TargetId)) {
        DiskReleaseTargetLifecycle(disk);
        return STATUS_NOT_FOUND;
    }
    DiskCompleteTargetPending(
        DeviceExtension,
        request->TargetId,
        instance,
        STATUS_DEVICE_NOT_CONNECTED);
    DiskReleaseTargetLifecycle(disk);

    DiskInitMessageStatus(Message, YumeDiskCommandRemoveDisk, STATUS_SUCCESS, 0);
    StorPortNotification(BusChangeDetected, DeviceExtension, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskHandleRemoveAllDisks(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    ULONG index;
    BOOLEAN closeSession;
    KIRQL oldIrql;
    UINT64 instances[YUMEDISK_MAX_TARGETS];

    closeSession = ((Message->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0);

    /* 清扫和建盘、单盘移除、系统移除共用 per-target 栅栏，这里一次取全部：
       任何一个 target 正在被另一个入口改动就整体返回 BUSY，由 KMDF 关闭
       owner 重试。拿到全部栅栏后，清扫期间实例号不会变，旧 owner 不会被
       新盘重置丢掉。 */
    if (!DiskTryAcquireAllTargetLifecycles(Extension)) {
        return STATUS_DEVICE_BUSY;
    }

    /* 关闭从拒绝新提交开始：先置 Closing 并清掉端点，再完成已有的 owner。
       owner 在提交时已经保存了回调，所以清扫仍然能通知它们；新提交从这一刻
       起一律失败，不会落在清扫之后。 */
    if (closeSession) {
        KeAcquireSpinLock(&Extension->ControlEndpointLock, &oldIrql);
        InterlockedExchange(&Extension->ControlEndpointClosing, 1);
        Extension->ControlCompletionRoutine = 0ull;
        KeReleaseSpinLock(&Extension->ControlEndpointLock, oldIrql);
    }

    /* Snapshot each target instance before it is deactivated. A concurrent
       CreateDisk can only reuse a target once Present is cleared, so a snapshot
       taken here identifies exactly the instance this sweep owns. If CreateDisk
       wins the race after deactivate, the instance check below makes the old
       sweep skip the new queues instead of resetting them. */
    RtlZeroMemory(instances, sizeof(instances));
    for (index = 0; index < Extension->MaxTargets; ++index) {
        instances[index] = DiskSnapshotInstance(&Extension->Disk[index]);
    }
    for (index = YUMEDISK_MIN_TARGET_ID; index <= YUMEDISK_MAX_USABLE_TARGET_ID; ++index) {
        (VOID)DiskDeactivateTarget(Extension, index);
    }

    /* 先完成 pending SRB 和事件槽，再由 DiskFreeQueuedState 摘除并完成
       posted 读/写批。关闭会话时两者都用取消状态，KMDF 收到后按既有逻辑
       完成对应的 WDFREQUEST。每个 target 都带自己的实例快照，旧 sweep 不会
       作用到复用后的新实例。 */
    for (index = 0; index < Extension->MaxTargets; ++index) {
        DiskCompleteTargetPending(
            DeviceExtension,
            index,
            instances[index],
            closeSession ? STATUS_CANCELLED : STATUS_DEVICE_NOT_CONNECTED);
    }
    DiskFreeQueuedStateForInstances(
        DeviceExtension,
        instances,
        closeSession ? STATUS_CANCELLED : STATUS_DEVICE_NOT_CONNECTED);

    if (closeSession) {
        KeAcquireSpinLock(&Extension->SessionLock, &oldIrql);
        Extension->CurrentSessionId = 0;
        Extension->NextEventId = 0;
        KeReleaseSpinLock(&Extension->SessionLock, oldIrql);
    }

    DiskReleaseAllTargetLifecycles(Extension);

    DiskInitMessageStatus(Message, YumeDiskCommandRemoveAllDisks, STATUS_SUCCESS, 0);
    StorPortNotification(BusChangeDetected, DeviceExtension, 0);
    return STATUS_SUCCESS;
}

static
NTSTATUS
DiskHandleAttachControl(
    _Inout_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    NTSTATUS status;
    KIRQL oldIrql;

    if (Message->Header.PayloadLength != sizeof(*endpoint)) {
        return STATUS_INVALID_PARAMETER;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;
    if (endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION ||
        endpoint->Size != sizeof(*endpoint) ||
        endpoint->CompletionRoutine == 0ull ||
        endpoint->MiniportContext != 0ull ||
        endpoint->SubmitRoutine != 0ull) {
        return STATUS_REVISION_MISMATCH;
    }

    status = STATUS_SUCCESS;
    KeAcquireSpinLock(&Extension->ControlEndpointLock, &oldIrql);
    if (Extension->ControlCompletionRoutine != 0ull) {
        /* The session that owns the endpoint has to detach first. */
        status = STATUS_DEVICE_BUSY;
    } else {
        Extension->ControlCompletionRoutine = endpoint->CompletionRoutine;
        InterlockedExchange(&Extension->ControlEndpointClosing, 0);
    }
    KeReleaseSpinLock(&Extension->ControlEndpointLock, oldIrql);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* An idle endpoint adopts the session here. The claim path deliberately
       ignores lifecycle commands, so this is the only place a session id is
       taken over. Stale slot state from a client that died without its close
       flag is not drained here: what is left of it no longer owns a live
       request, and neither the close path on the next teardown nor the
       endpoint's own guard needs it gone in order to make progress. */
    if (Message->Header.SessionId != 0ull) {
        KeAcquireSpinLock(&Extension->SessionLock, &oldIrql);
        Extension->CurrentSessionId = Message->Header.SessionId;
        Extension->NextEventId = 0;
        KeReleaseSpinLock(&Extension->SessionLock, oldIrql);
    }

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Extension;
    endpoint->SubmitRoutine = (UINT64)(ULONG_PTR)DiskSubmitControlCommand;

    DiskInitMessageStatus(Message, YumeDiskCommandAttachControl, STATUS_SUCCESS, sizeof(*endpoint));
    return STATUS_SUCCESS;
}

/* Dropping the callback is the detach: from here on no deferred slot reports
   back, and a slot kept from before the detach finds no endpoint to report to. */
static
NTSTATUS
DiskHandleDetachControl(
    _Inout_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    KIRQL oldIrql;

    if (Message->Header.PayloadLength != sizeof(*endpoint)) {
        return STATUS_INVALID_PARAMETER;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;
    if (endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION ||
        endpoint->Size != sizeof(*endpoint)) {
        return STATUS_REVISION_MISMATCH;
    }

    KeAcquireSpinLock(&Extension->ControlEndpointLock, &oldIrql);
    Extension->ControlCompletionRoutine = 0ull;
    InterlockedExchange(&Extension->ControlEndpointClosing, 0);
    KeReleaseSpinLock(&Extension->ControlEndpointLock, oldIrql);

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Extension;
    endpoint->SubmitRoutine = 0ull;

    DiskInitMessageStatus(Message, YumeDiskCommandDetachControl, STATUS_SUCCESS, sizeof(*endpoint));
    return STATUS_SUCCESS;
}

NTSTATUS
DiskSubmitControlCommand(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token
)
{
    PDEVICE_CONTEXT extension;
    YUME_SLOT_OWNER owner;
    NTSTATUS status;
    KIRQL oldIrql;

    if (MiniportContext == 0ull || CompletionContext == 0ull ||
        Message == NULL || Token == 0ull) {
        return STATUS_INVALID_PARAMETER;
    }

    extension = (PDEVICE_CONTEXT)(ULONG_PTR)MiniportContext;

    if (MessageSize < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        Message->Header.Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        Message->Header.Size > MessageSize ||
        (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + Message->Header.PayloadLength) > Message->Header.Size) {
        return STATUS_INVALID_PARAMETER;
    }

    /* CompletionContext belongs to this submission, so it is taken from the
       call and not from the endpoint: a slot can outlive the call and is
       reported back to whoever submitted it. */
    KeAcquireSpinLock(&extension->ControlEndpointLock, &oldIrql);
    owner.Srb = NULL;
    owner.Token = Token;
    owner.CompletionContext = CompletionContext;
    owner.CompletionRoutine = extension->ControlCompletionRoutine;
    owner.Command = Message->Header.Command;
    if (extension->ControlEndpointClosing != 0) {
        status = STATUS_DELETE_PENDING;
    } else if (owner.CompletionRoutine == 0ull) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&extension->ControlEndpointLock, oldIrql);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    KeAcquireSpinLock(&extension->SessionLock, &oldIrql);
    status = DiskClaimSessionLocked(extension, &Message->Header);
    KeReleaseSpinLock(&extension->SessionLock, oldIrql);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    switch (Message->Header.Command) {
    case YumeDiskCommandSubmitEventSlot:
        status = DiskHandleSubmitEventSlotIoctl(extension, &owner, Message);
        break;
    case YumeDiskCommandReadBatch:
        status = DiskHandleReadBatchIoctl(extension, &owner, Message);
        break;
    case YumeDiskCommandWriteBatch:
        status = DiskHandleWriteBatchIoctl(extension, &owner, Message);
        break;
    case YumeDiskCommandAdoptStagingAck:
        status = DiskHandleAdoptStagingAck(extension, Message);
        break;
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    return status;
}

BOOLEAN
DiskHandleIoControlSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    PDEVICE_CONTEXT extension;
    PSRB_IO_CONTROL srbIoControl;
    PYUMEDISK_MESSAGE message;
    NTSTATUS status;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    if (Srb->DataBuffer == NULL ||
        Srb->DataTransferLength < (ULONG)(sizeof(SRB_IO_CONTROL) + YUMEDISK_MESSAGE_BASE_SIZE)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    srbIoControl = (PSRB_IO_CONTROL)Srb->DataBuffer;
    if (srbIoControl->HeaderLength != sizeof(SRB_IO_CONTROL) ||
        RtlCompareMemory(
            srbIoControl->Signature,
            YUMEDISK_MINIPORT_SIGNATURE,
            sizeof(srbIoControl->Signature)) != sizeof(srbIoControl->Signature)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    if (Srb->DataTransferLength < (ULONG)(sizeof(SRB_IO_CONTROL) + srbIoControl->Length) ||
        srbIoControl->Length < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    message = (PYUMEDISK_MESSAGE)(srbIoControl + 1);
    if (message->Header.Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        message->Header.Size > srbIoControl->Length ||
        (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + message->Header.PayloadLength) > message->Header.Size) {
        DiskInitMessageStatus(message, message->Header.Command, STATUS_REVISION_MISMATCH, 0);
        DiskCompleteIoctlSrb(Srb, srbIoControl, STATUS_REVISION_MISMATCH, message->Header.Size);
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    /* 关闭会话后端点只接受生命周期命令和幂等的清扫。CreateDisk 等命令
       从这里进来的话，会在 CurrentSessionId 已清空后重新认领会话号，把
       已经关闭的会话装回去；AttachControl、DetachControl、只读的
       QueryScsiInfo 和重复的 RemoveAllDisks 仍然放行。 */
    if (extension->ControlEndpointClosing != 0) {
        switch (message->Header.Command) {
        case YumeDiskCommandAttachControl:
        case YumeDiskCommandDetachControl:
        case YumeDiskCommandQueryScsiInfo:
        case YumeDiskCommandRemoveAllDisks:
            break;
        default:
            status = STATUS_DELETE_PENDING;
            DiskInitMessageStatus(message, message->Header.Command, status, 0);
            DiskCompleteIoctlSrb(Srb, srbIoControl, status, message->Header.Size);
            StorPortNotification(RequestComplete, DeviceExtension, Srb);
            return TRUE;
        }
    }

    KeAcquireSpinLock(&extension->SessionLock, &oldIrql);
    status = DiskClaimSessionLocked(extension, &message->Header);
    KeReleaseSpinLock(&extension->SessionLock, oldIrql);

    if (!NT_SUCCESS(status)) {
        DiskInitMessageStatus(message, message->Header.Command, status, 0);
        DiskCompleteIoctlSrb(Srb, srbIoControl, status, message->Header.Size);
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    switch (message->Header.Command) {
    case YumeDiskCommandQueryScsiInfo:
        status = DiskHandleQueryScsiInfo(extension, message);
        break;
    case YumeDiskCommandCreateDisk:
        status = DiskHandleCreateDisk(DeviceExtension, extension, message);
        break;
    case YumeDiskCommandNotifyDataChanged:
        status = DiskHandleNotifyDataChanged(DeviceExtension, extension, message);
        break;
    case YumeDiskCommandAdoptStagingAck:
        status = DiskHandleAdoptStagingAck(extension, message);
        break;
    case YumeDiskCommandRemoveDisk:
        status = DiskHandleRemoveDisk(DeviceExtension, extension, message);
        break;
    case YumeDiskCommandRemoveAllDisks:
        status = DiskHandleRemoveAllDisks(DeviceExtension, extension, message);
        break;
    case YumeDiskCommandAttachControl:
        status = DiskHandleAttachControl(extension, message);
        break;
    case YumeDiskCommandDetachControl:
        status = DiskHandleDetachControl(extension, message);
        break;
    case YumeDiskCommandCancelSlot:
        status = DiskHandleCancelSlotIoctl(DeviceExtension, message);
        if (!NT_SUCCESS(status)) {
            DiskInitMessageStatus(message, message->Header.Command, status, 0);
        }
        break;
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        DiskInitMessageStatus(message, message->Header.Command, status, 0);
        break;
    }

    DiskCompleteIoctlSrb(Srb, srbIoControl, status, message->Header.Size);
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}
