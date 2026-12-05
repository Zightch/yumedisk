#include "control.h"

#include "..\\core\\job.h"
#include "..\\core\\memory.h"
#include "..\\media\\media.h"
#include "..\\queue\\read\\batch.h"
#include "..\\queue\\write\\write.h"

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

/* 分配一个 SRB 作业。参数不复制：SRB 在作业挂起期间由 miniport 持有，
   执行时直接从 Srb->DataBuffer 读 message。 */
static
PYUME_JOB
DiskAllocJob(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ YUME_JOB_KIND Kind,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    PYUME_JOB job;

    job = (PYUME_JOB)DiskAlloc(sizeof(*job));
    if (job == NULL) {
        return NULL;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = Kind;
    job->Srb = Srb;
    job->Extension = Extension;
    job->Status = STATUS_PENDING;
    return job;
}

/* 提交作业。STATUS_PENDING 表示 SRB 已经交给 worker：不要填 message、不要
   完成 SRB。其它返回值表示作业没有执行，作业已释放，按普通错误完成 SRB。 */
static
NTSTATUS
DiskSubmitLifecycleJob(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_JOB Job,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG Command
)
{
    NTSTATUS status;

    status = DiskSubmitJob(Extension, Job);
    if (status == STATUS_PENDING) {
        return STATUS_PENDING;
    }

    DiskFree(Job);
    DiskInitMessageStatus(Message, Command, status, 0);
    return status;
}

static
NTSTATUS
DiskHandleCreateDisk(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_CREATE_DISK request;
    PYUME_JOB job;

    UNREFERENCED_PARAMETER(DeviceExtension);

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

    job = DiskAllocJob(Extension, YumeJobCreate, Srb);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return DiskSubmitLifecycleJob(
        Extension,
        job,
        Message,
        YumeDiskCommandCreateDisk);
}

static
NTSTATUS
DiskHandleRemoveDisk(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUMEDISK_REMOVE_DISK request;
    PYUME_JOB job;

    UNREFERENCED_PARAMETER(DeviceExtension);

    if (Message->Header.PayloadLength < sizeof(YUMEDISK_REMOVE_DISK)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_REMOVE_DISK)Message->Payload;
    if (request->TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(request->TargetId)) {
        return STATUS_INVALID_PARAMETER;
    }

    job = DiskAllocJob(Extension, YumeJobRemove, Srb);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return DiskSubmitLifecycleJob(
        Extension,
        job,
        Message,
        YumeDiskCommandRemoveDisk);
}

static
NTSTATUS
DiskHandleRemoveAllDisks(
    _In_ PVOID DeviceExtension,
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PYUME_JOB job;
    KIRQL oldIrql;
    BOOLEAN closeSession;

    UNREFERENCED_PARAMETER(DeviceExtension);

    closeSession = ((Message->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0);

    job = DiskAllocJob(Extension, YumeJobRemoveAll, Srb);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* 关闭会话的准入闸门保持同步：先拒绝新提交、清掉端点和会话号，再把
       清扫排进作业槽。否则排队窗口里到达的 CreateDisk 可能已经认领会话，
       清扫结束后又把盘建回来。 */
    if (closeSession) {
        KeAcquireSpinLock(&Extension->ControlEndpointLock, &oldIrql);
        InterlockedExchange(&Extension->ControlEndpointClosing, 1);
        Extension->ControlCompletionRoutine = 0ull;
        KeReleaseSpinLock(&Extension->ControlEndpointLock, oldIrql);

        KeAcquireSpinLock(&Extension->SessionLock, &oldIrql);
        Extension->CurrentSessionId = 0;
        Extension->NextEventId = 0;
        KeReleaseSpinLock(&Extension->SessionLock, oldIrql);
    }

    return DiskSubmitLifecycleJob(
        Extension,
        job,
        Message,
        YumeDiskCommandRemoveAllDisks);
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
       flag is not drained here (边界 C7，接受): those batches and pending
       reads/writes no longer have a live submitter, and their owner is the
       next definite teardown — a session close sweep or adapter unload — which
       completes them with the queue's own status. The attach path does not
       invent an earlier drain: it cannot know whether the dead client's
       output buffers still exist. */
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
        status = DiskHandleCreateDisk(DeviceExtension, extension, Srb, message);
        break;
    case YumeDiskCommandNotifyDataChanged:
        status = DiskHandleNotifyDataChanged(DeviceExtension, extension, message);
        break;
    case YumeDiskCommandAdoptStagingAck:
        status = DiskHandleAdoptStagingAck(extension, message);
        break;
    case YumeDiskCommandRemoveDisk:
        status = DiskHandleRemoveDisk(DeviceExtension, extension, Srb, message);
        break;
    case YumeDiskCommandRemoveAllDisks:
        status = DiskHandleRemoveAllDisks(DeviceExtension, extension, Srb, message);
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

    /* 生命周期作业已入队：message 由 worker 在作业完成后填，SRB 也由它
       RequestComplete。这里返回 TRUE 表示 SRB 归 miniport，不能再碰。 */
    if (status == STATUS_PENDING) {
        return TRUE;
    }

    DiskCompleteIoctlSrb(Srb, srbIoControl, status, message->Header.Size);
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}
