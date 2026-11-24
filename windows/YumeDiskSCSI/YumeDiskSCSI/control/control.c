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
    PMDL* mediaMdls;
    ULONG mediaMdlCount;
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

    DiskResetDiskStorage(disk);
    diskSize = request->SectorCount * request->SectorSize;

    mediaBase = NULL;
    mediaMdls = NULL;
    mediaMdlCount = 0;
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
            MmUnmapViewInSystemSpace(mediaBase);
            DiskReleaseTargetLifecycle(disk);
            return STATUS_INVALID_PARAMETER;
        }

        /* Small views are locked so the copy can run in HwStartIo. Large
           file-backed views stay pageable and are copied by the PASSIVE media
           worker; locking a multi-gigabyte file here would page in the whole
           image during create. A failed lock is not fatal: the pageable worker
           handles the view. */
        if (diskSize <= YUMEDISK_MEDIA_LOCK_MAX_BYTES) {
            if (!NT_SUCCESS(DiskMediaLockView(
                    mediaBase,
                    diskSize,
                    &mediaMdls,
                    &mediaMdlCount))) {
                mediaMdls = NULL;
                mediaMdlCount = 0;
            }
        } else {
            mediaMdls = NULL;
            mediaMdlCount = 0;
        }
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
    disk->MediaMdls = mediaMdls;
    disk->MediaMdlCount = mediaMdlCount;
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

    closeSession = ((Message->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0);

    /* 关闭从拒绝新提交开始：先置 Closing 并清掉端点，再完成已有的 owner。
       owner 在提交时已经保存了回调，所以清扫仍然能通知它们；新提交从这一刻
       起一律失败，不会落在清扫之后。 */
    if (closeSession) {
        KeAcquireSpinLock(&Extension->ControlEndpointLock, &oldIrql);
        InterlockedExchange(&Extension->ControlEndpointClosing, 1);
        Extension->ControlCompletionRoutine = 0ull;
        KeReleaseSpinLock(&Extension->ControlEndpointLock, oldIrql);
    }

    for (index = YUMEDISK_MIN_TARGET_ID; index <= YUMEDISK_MAX_USABLE_TARGET_ID; ++index) {
        (VOID)DiskDeactivateTarget(Extension, index);
    }

    DiskCompleteAllPending(DeviceExtension, STATUS_DEVICE_NOT_CONNECTED);
    DiskFreeQueuedState(DeviceExtension);

    if (closeSession) {
        KeAcquireSpinLock(&Extension->SessionLock, &oldIrql);
        Extension->CurrentSessionId = 0;
        Extension->NextEventId = 0;
        KeReleaseSpinLock(&Extension->SessionLock, oldIrql);
    }

    DiskInitMessageStatus(Message, YumeDiskCommandRemoveAllDisks, STATUS_SUCCESS, 0);
    StorPortNotification(BusChangeDetected, DeviceExtension, 0);
    return STATUS_SUCCESS;
}

/* Slot commands arriving over the miniport IOCTL are owned by their SRB; the
   direct control endpoint has none, so it hands the KMDF token and callback
   here instead. Both ends then travel through the same queue handlers. */
static
VOID
DiskInitSlotOwnerFromSrb(
    _Out_ PYUME_SLOT_OWNER Owner,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG Command
)
{
    Owner->Srb = Srb;
    Owner->Token = 0ull;
    Owner->CompletionContext = 0ull;
    Owner->CompletionRoutine = 0ull;
    Owner->Command = Command;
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
    case YumeDiskCommandWriteAckBatch:
    {
        /* Write acks are synchronous: the caller waits for this call to
           return, so the SRBs this batch settles are completed before the
           command reports back, exactly like the SRB_IO_CONTROL path. */
        LIST_ENTRY deferredWriteCompletions;

        InitializeListHead(&deferredWriteCompletions);
        status = DiskHandleWriteAckBatchIoctl(extension, Message, &deferredWriteCompletions);
        if (!NT_SUCCESS(status)) {
            DiskInitMessageStatus(Message, Message->Header.Command, status, 0);
        }
        DiskCompleteDeferredWriteCompletions(extension, &deferredWriteCompletions);
        break;
    }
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
    YUME_SLOT_OWNER slotOwner;
    LIST_ENTRY deferredWriteCompletions;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    InitializeListHead(&deferredWriteCompletions);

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
    case YumeDiskCommandSubmitEventSlot:
        Srb->SrbStatus = SRB_STATUS_PENDING;
        DiskInitSlotOwnerFromSrb(&slotOwner, Srb, message->Header.Command);
        status = DiskHandleSubmitEventSlotIoctl(DeviceExtension, &slotOwner, message);
        if (status == STATUS_PENDING) {
            return TRUE;
        }
        DiskInitMessageStatus(message, message->Header.Command, status, 0);
        break;
    case YumeDiskCommandAttachControl:
        status = DiskHandleAttachControl(extension, message);
        break;
    case YumeDiskCommandDetachControl:
        status = DiskHandleDetachControl(extension, message);
        break;
    case YumeDiskCommandWriteAckBatch:
        status = DiskHandleWriteAckBatchIoctl(DeviceExtension, message, &deferredWriteCompletions);
        if (!NT_SUCCESS(status)) {
            DiskInitMessageStatus(message, message->Header.Command, status, 0);
        }
        break;
    case YumeDiskCommandWriteBatch:
        Srb->SrbStatus = SRB_STATUS_PENDING;
        DiskInitSlotOwnerFromSrb(&slotOwner, Srb, message->Header.Command);
        status = DiskHandleWriteBatchIoctl(DeviceExtension, &slotOwner, message);
        if (status == STATUS_PENDING) {
            return TRUE;
        }
        DiskInitMessageStatus(message, message->Header.Command, status, 0);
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
    DiskCompleteDeferredWriteCompletions(DeviceExtension, &deferredWriteCompletions);
    return TRUE;
}
