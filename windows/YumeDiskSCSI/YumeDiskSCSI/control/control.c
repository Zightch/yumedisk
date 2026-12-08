/*++
    control/control.c - IOCTL_SCSI_MINIPORT 控制面与直连端点。

    校验顺序照 2026-12-07-driver-protocol-contract.md §4.4：
      DataBuffer / 长度 -> HeaderLength / 签名 / Length -> 消息头 -> 命令。
    输入与输出是同一块缓冲（原地应答），应答大小不超过请求的 Length。
--*/

#include "../core/defs.h"

#define YD_IOCTL_HEADER_SIZE ((ULONG)sizeof(SRB_IO_CONTROL))
#define YD_MIN_MESSAGE_SIZE  YD_MESSAGE_BASE

static
PYUMEDISK_MESSAGE
YdIoctlMessage(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    return (PYUMEDISK_MESSAGE)((PUCHAR)Srb->DataBuffer + YD_IOCTL_HEADER_SIZE);
}

static
VOID
YdIoctlComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS ReturnCode,
    _In_ ULONG MessageSize)
{
    PSRB_IO_CONTROL ioctl = (PSRB_IO_CONTROL)Srb->DataBuffer;

    ioctl->ReturnCode = (ULONG)ReturnCode;
    ioctl->Length = MessageSize;
    Srb->DataTransferLength = YD_IOCTL_HEADER_SIZE + MessageSize;
    SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
    SrbSetScsiStatus(Srb, 0x00);

    StorPortNotification(RequestComplete, Adapter->StorPortHandle, Srb);
}

static
VOID
YdIoctlInvalid(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
    SrbSetScsiStatus(Srb, 0x00);
    StorPortNotification(RequestComplete, Adapter->StorPortHandle, Srb);
}

/* 写应答消息头并完成 SRB。Size 是响应消息的总字节数。 */
static
VOID
YdRespondMessage(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status,
    _In_ ULONG Size,
    _In_ ULONG PayloadLength)
{
    PYUMEDISK_MESSAGE message = YdIoctlMessage(Srb);

    YD_TRACE_ARG2("CTL:rsp", message->Header.Command, Status);

    message->Header.Status = Status;
    message->Header.Size = Size;
    message->Header.PayloadLength = PayloadLength;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;

    YdIoctlComplete(Adapter, Srb, Status, Size);
}

/* 生命周期作业完成后由控制器调用：写响应头，SRB 成功。 */
VOID
YdControlCompleteJob(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status)
{
    YdRespondMessage(Adapter, Srb, Status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

/* ------------------------------------------------------------------ */
/* 会话 / 端点命令                                                      */
/* ------------------------------------------------------------------ */

static
VOID
YdHandleQueryScsiInfo(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message)
{
    PYUMEDISK_SCSI_INFO info;

    if (Message->Header.Size < 60) {
        YdRespondMessage(Adapter, Srb, STATUS_BUFFER_TOO_SMALL, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    info = (PYUMEDISK_SCSI_INFO)Message->Payload;
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;
    RtlCopyMemory(info->AdapterSignature, YUMEDISK_MINIPORT_SIGNATURE, 7);
    info->AdapterSignature[7] = 0;

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 60, sizeof(YUMEDISK_SCSI_INFO));
}

static
VOID
YdHandleAttachControl(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SUCCESS;

    if ((PayloadLength != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
        (Message->Header.Size < 88)) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;

    if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
        (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
        (endpoint->CompletionRoutine == 0) ||
        (endpoint->MiniportContext != 0) ||
        (endpoint->SubmitRoutine != 0)) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    if (Adapter->EndpointAttached) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Adapter->EndpointAttached = TRUE;
        Adapter->EndpointClosing = FALSE;
        Adapter->CompletionRoutine = endpoint->CompletionRoutine;
        if (Message->Header.SessionId != 0) {
            Adapter->CurrentSessionId = Message->Header.SessionId;
            /* EventId 在 adapter 生命周期内只增不重置：重置会让新会话的编号与
               上一会话遗留的请求重合，ack 就可能命中旧对象。 */
        }
    }
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    if (!NT_SUCCESS(status)) {
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Adapter;
    endpoint->SubmitRoutine = (UINT64)(ULONG_PTR)&YdControlSubmit;

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 88, sizeof(YUMEDISK_CONTROL_ENDPOINT));
}

static
VOID
YdHandleDetachControl(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    KIRQL oldIrql;

    if ((PayloadLength != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
        (Message->Header.Size < 88)) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;

    if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
        (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT))) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    Adapter->CompletionRoutine = 0;
    Adapter->EndpointAttached = FALSE;
    /* 闸门只由 AttachControl 打开：detach 之后仍然保持关闭，关闭会话不会被
       一次迟到的 detach 重新放行。 */
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Adapter;
    endpoint->SubmitRoutine = 0;

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 88, sizeof(YUMEDISK_CONTROL_ENDPOINT));
}

/* ------------------------------------------------------------------ */
/* 生命周期命令                                                         */
/* ------------------------------------------------------------------ */

static
NTSTATUS
YdValidateCreateDisk(
    _In_ const YUMEDISK_CREATE_DISK *Create)
{
    if (Create->TargetId > YD_MAX_USABLE_TARGET) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Create->SectorSize == 0 || Create->SectorCount == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Create->SectorCount > MAXULONGLONG / Create->SectorSize) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Create->ReadSplitBytes != 0) {
        if ((Create->ReadSplitBytes < Create->SectorSize) ||
            ((Create->ReadSplitBytes % Create->SectorSize) != 0)) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}

static
VOID
YdHandleCreateDisk(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_CREATE_DISK *create;
    NTSTATUS status;
    YD_JOB *job;

    if ((PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) ||
        (Message->Header.Size < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CREATE_DISK))) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    create = (const YUMEDISK_CREATE_DISK *)Message->Payload;

    if (Message->Header.TargetId != create->TargetId) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    status = YdValidateCreateDisk(create);
    if (!NT_SUCCESS(status)) {
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    job = YdJobAllocate(Adapter);
    if (job == NULL) {
        YdRespondMessage(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdJobCreate;
    job->TargetId = create->TargetId;
    job->SessionId = Message->Header.SessionId;
    job->Result = STATUS_SUCCESS;
    job->Ioctl = TRUE;
    job->Srb = Srb;
    RtlCopyMemory(&job->Create, create, sizeof(job->Create));

    status = YdControllerPrepareJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    status = YdControllerSubmitJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
    }
}

static
VOID
YdHandleRemoveDisk(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_REMOVE_DISK *remove;
    YD_JOB *job;
    NTSTATUS status;

    if ((PayloadLength < sizeof(YUMEDISK_REMOVE_DISK)) ||
        (Message->Header.Size < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_REMOVE_DISK))) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    remove = (const YUMEDISK_REMOVE_DISK *)Message->Payload;

    if ((remove->TargetId > YD_MAX_USABLE_TARGET) ||
        (remove->TargetId != Message->Header.TargetId) ||
        (remove->Flags != 0)) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    job = YdJobAllocate(Adapter);
    if (job == NULL) {
        YdRespondMessage(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdJobRemove;
    job->TargetId = remove->TargetId;
    job->SessionId = Message->Header.SessionId;
    job->Result = STATUS_SUCCESS;
    job->Ioctl = TRUE;
    job->Srb = Srb;

    status = YdControllerPrepareJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    status = YdControllerSubmitJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
    }
}

static
VOID
YdHandleRemoveAllDisks(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message)
{
    BOOLEAN closeSession = ((Message->Header.Flags & YUMEDISK_SESSION_CLOSE_FLAG) != 0);
    YD_JOB *job;
    NTSTATUS status;

    job = YdJobAllocate(Adapter);
    if (job == NULL) {
        YdRespondMessage(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdJobRemoveAll;
    job->TargetId = YD_ALL_TARGETS;
    job->SessionId = Message->Header.SessionId;
    job->CloseSession = closeSession;
    job->Result = STATUS_SUCCESS;
    job->Ioctl = TRUE;
    job->Srb = Srb;

    /* 先分配（作业 + 每个 target 一个队列单元），再做关闭闸门。
       入队不再可能因为分配失败而失败。 */
    status = YdControllerPrepareJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    /* 关闭会话：清会话号、关端点闸门，仍然在本次 HwStartIo 里同步生效。 */
    if (closeSession) {
        YdSessionBeginClose(Adapter);
    }

    status = YdControllerSubmitJob(Adapter, job);
    if (!NT_SUCCESS(status)) {
        YdJobFree(Adapter, job);
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
    }
}

static
VOID
YdHandleNotifyDataChanged(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    STOR_ADDR_BTL8 address;
    ULONG targetId = Message->Header.TargetId;

    if (PayloadLength != 0) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }
    if (targetId > YD_MAX_USABLE_TARGET) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    if (!YdStateNotifyDataChanged(&Adapter->Targets[targetId])) {
        YdRespondMessage(Adapter, Srb, STATUS_NOT_FOUND, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    RtlZeroMemory(&address, sizeof(address));
    address.Type = STOR_ADDRESS_TYPE_BTL8;
    address.AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
    address.Path = (UCHAR)YD_ROOT_PATH_ID;
    address.Target = (UCHAR)targetId;
    address.Lun = (UCHAR)YD_ROOT_LUN;

    StorPortAsyncNotificationDetected(Adapter->StorPortHandle,
                                      (PSTOR_ADDRESS)&address,
                                      RAID_ASYNC_NOTIFY_FLAG_MEDIA_STATUS);

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

static
VOID
YdHandleCancelSlot(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_CANCEL_SLOT *cancel;
    YD_TARGET *target;
    BOOLEAN found;

    if ((PayloadLength != sizeof(YUMEDISK_CANCEL_SLOT)) ||
        (Message->Header.Size < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CANCEL_SLOT))) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    cancel = (const YUMEDISK_CANCEL_SLOT *)Message->Payload;

    if ((cancel->SlotId == 0) ||
        (cancel->TargetId > YD_MAX_USABLE_TARGET) ||
        (cancel->TargetId != Message->Header.TargetId) ||
        ((cancel->SlotType != YumeDiskSlotTypeRead) &&
         (cancel->SlotType != YumeDiskSlotTypeWrite))) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    target = &Adapter->Targets[cancel->TargetId];

    if (cancel->SlotType == YumeDiskSlotTypeRead) {
        found = YdReadCancelBatch(target, cancel->SlotId, STATUS_CANCELLED);
    } else {
        found = YdWriteCancelBatch(target, cancel->SlotId, STATUS_CANCELLED);
    }

    if (!found) {
        YdRespondMessage(Adapter, Srb, STATUS_NOT_FOUND, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

static
VOID
YdHandleAdoptStagingAck(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_ADOPT_STAGING_ACK *ack;
    ULONG targetId = Message->Header.TargetId;

    if ((PayloadLength < sizeof(YUMEDISK_ADOPT_STAGING_ACK)) ||
        (targetId > YD_MAX_USABLE_TARGET)) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    ack = (const YUMEDISK_ADOPT_STAGING_ACK *)Message->Payload;

    if (!YdStateAcceptEjectAnswer(&Adapter->Targets[targetId],
                                  ack->Reserved,
                                  (NTSTATUS)ack->Status)) {
        /* 不在等待窗口 / attempt 不匹配：不改任何状态。 */
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

/* ------------------------------------------------------------------ */
/* IOCTL 入口                                                          */
/* ------------------------------------------------------------------ */

static
BOOLEAN
YdCommandNeedsSession(
    _In_ ULONG Command)
{
    switch (Command) {
    case YumeDiskCommandQueryScsiInfo:
    case YumeDiskCommandAttachControl:
    case YumeDiskCommandDetachControl:
    case YumeDiskCommandRemoveAllDisks:
        return FALSE;
    default:
        return TRUE;
    }
}

static
BOOLEAN
YdCommandIgnoresCloseGate(
    _In_ ULONG Command)
{
    switch (Command) {
    case YumeDiskCommandQueryScsiInfo:
    case YumeDiskCommandAttachControl:
    case YumeDiskCommandDetachControl:
    case YumeDiskCommandRemoveAllDisks:
        return TRUE;
    default:
        return FALSE;
    }
}

BOOLEAN
YdControlIoctl(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSRB_IO_CONTROL ioctl;
    PYUMEDISK_MESSAGE message;
    ULONG payloadLength = 0;
    ULONG command;
    NTSTATUS status;

    if ((Srb->DataBuffer == NULL) ||
        (Srb->DataTransferLength < YD_IOCTL_HEADER_SIZE + YD_MIN_MESSAGE_SIZE)) {
        YD_TRACE_ARG2("CTL:small", Srb->DataTransferLength, 0);
        YdIoctlInvalid(Adapter, Srb);
        return TRUE;
    }

    ioctl = (PSRB_IO_CONTROL)Srb->DataBuffer;

    if (ioctl->HeaderLength != YD_IOCTL_HEADER_SIZE) {
        YD_TRACE_ARG2("CTL:hdrlen", ioctl->HeaderLength, YD_IOCTL_HEADER_SIZE);
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    if (!RtlEqualMemory(ioctl->Signature, YUMEDISK_MINIPORT_SIGNATURE, 7)) {
        YD_TRACE_ARG2("CTL:sig",
                      ((PULONG)ioctl->Signature)[0],
                      ((PULONG)ioctl->Signature)[1]);
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    if ((Srb->DataTransferLength < YD_IOCTL_HEADER_SIZE + ioctl->Length) ||
        (ioctl->Length < YD_MIN_MESSAGE_SIZE)) {
        YD_TRACE_ARG2("CTL:hdr", ioctl->Length, Srb->DataTransferLength);
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    message = YdIoctlMessage(Srb);

    status = YdValidateHeader(message, ioctl->Length, &payloadLength);
    if (!NT_SUCCESS(status)) {
        YD_TRACE_ARG2("CTL:val", status, message->Header.Size);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    command = message->Header.Command;

    YD_TRACE_ARG2("CTL:cmd", command, (ULONG)message->Header.SessionId);

    if (!YdCommandIgnoresCloseGate(command)) {
        status = YdEndpointCheck(Adapter, FALSE);
        if (!NT_SUCCESS(status)) {
            YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
            return TRUE;
        }
    }

    if (YdCommandNeedsSession(command)) {
        status = YdSessionCheck(Adapter, message->Header.SessionId);
        if (!NT_SUCCESS(status)) {
            YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
            return TRUE;
        }
    }

    switch (command) {
    case YumeDiskCommandQueryScsiInfo:
        YdHandleQueryScsiInfo(Adapter, Srb, message);
        break;

    case YumeDiskCommandCreateDisk:
        YdHandleCreateDisk(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandRemoveDisk:
        YdHandleRemoveDisk(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandRemoveAllDisks:
        YdHandleRemoveAllDisks(Adapter, Srb, message);
        break;

    case YumeDiskCommandNotifyDataChanged:
        YdHandleNotifyDataChanged(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandCancelSlot:
        YdHandleCancelSlot(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandAttachControl:
        YdHandleAttachControl(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandDetachControl:
        YdHandleDetachControl(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandAdoptStagingAck:
        YdHandleAdoptStagingAck(Adapter, Srb, message, payloadLength);
        break;

    default:
        /* 命令不在分发表里：无消息体。 */
        YdIoctlComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST, 0);
        break;
    }

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 直连端点                                                             */
/* ------------------------------------------------------------------ */

LONG
YdControlSubmit(
    _In_ UINT64 MiniportContext,
    _In_ UINT64 CompletionContext,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ UINT64 Token)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)(ULONG_PTR)MiniportContext;
    NTSTATUS status;
    NTSTATUS sessionStatus;
    UINT64 routine = 0;

    YD_TRACE_ARG2("SUB:in", Message->Header.Command, MessageSize);

    if ((adapter == NULL) || (Message == NULL) || (Token == 0)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MessageSize < YD_MESSAGE_BASE) {
        return STATUS_INVALID_PARAMETER;
    }

    status = YdEndpointReady(adapter);
    if (!NT_SUCCESS(status)) {
        YD_TRACE_ARG("SUB:notready", status);
        return status;
    }

    if (!YdEndpointGetRoutine(adapter, &routine)) {
        YD_TRACE_ON("SUB:noroutine");
        return STATUS_DEVICE_NOT_READY;
    }

    sessionStatus = YdSessionCheck(adapter, Message->Header.SessionId);
    if (!NT_SUCCESS(sessionStatus)) {
        YD_TRACE_ARG2("SUB:session", sessionStatus, (ULONG)Message->Header.SessionId);
        return sessionStatus;
    }

    switch (Message->Header.Command) {
    case YumeDiskCommandSubmitEventSlot:
        status = YdEventSubmitSlot(adapter, Message, MessageSize,
                                   CompletionContext, Token, routine);
        break;

    case YumeDiskCommandReadBatch:
        status = YdReadBatchSubmit(adapter, Message, MessageSize,
                                   CompletionContext, Token, routine);
        break;

    case YumeDiskCommandWriteBatch:
        status = YdWriteBatchSubmit(adapter, Message, MessageSize,
                                    CompletionContext, Token, routine);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    YD_TRACE_ARG2("SUB:ret", Message->Header.Command, status);
    return status;
}
