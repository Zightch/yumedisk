/*++
    control/control.c - IOCTL_SCSI_MINIPORT 同步命令分发。

    命令表：AttachControl(30)、DetachControl(31)、
    ConfigureUnit(40)、RemoveUnit(41)、StopResponse(34)、
    NotifyDataChanged(7)。输入与输出是同一块缓冲，应答不超过请求长度。

    异步命令（ReadBatch/WriteBatch/SubmitEventSlot/WatchUnitStop/CancelSlot）
    走 control/endpoint.c 的直连 SubmitRoutine。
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

    message->Header.Status = Status;
    message->Header.Size = Size;
    message->Header.PayloadLength = PayloadLength;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;

    YdIoctlComplete(Adapter, Srb, Status, Size);
}

/* ------------------------------------------------------------------ */
/* 会话 / 端点命令                                                      */
/* ------------------------------------------------------------------ */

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
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;

    if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
        (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
        (endpoint->CompletionRoutine == 0) ||
        (endpoint->MiniportContext != 0) ||
        (endpoint->SubmitRoutine != 0)) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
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
            /* EventId 在 adapter 生命周期内只增不重置，避免新会话命中旧对象。 */
        }
    }
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    if (!NT_SUCCESS(status)) {
        YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    /* 新会话打开：事件通道从关闭态复位。 */
    YdEventInitChannel(Adapter);

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Adapter;
    endpoint->SubmitRoutine = (UINT64)(ULONG_PTR)&YdControlSubmit;

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 88,
                     sizeof(YUMEDISK_CONTROL_ENDPOINT));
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
    BOOLEAN attached;
    BOOLEAN sessionMatch;
    KIRQL oldIrql;

    if ((PayloadLength != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
        (Message->Header.Size < 88)) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)Message->Payload;

    if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
        (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT))) {
        YdRespondMessage(Adapter, Srb, STATUS_REVISION_MISMATCH,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    attached = Adapter->EndpointAttached;
    sessionMatch = (Adapter->CurrentSessionId != 0) &&
                   (Message->Header.SessionId == Adapter->CurrentSessionId);
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    if (!attached) {
        /* 端点未挂：幂等成功，不碰单元和事件通道。 */
        endpoint->MiniportContext = (UINT64)(ULONG_PTR)Adapter;
        endpoint->SubmitRoutine = 0;
        YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 88,
                         sizeof(YUMEDISK_CONTROL_ENDPOINT));
        return;
    }

    if (!sessionMatch) {
        /* Detach 也必须归属校验：别的会话不能摘掉当前端点。 */
        YdRespondMessage(Adapter, Srb, STATUS_SHARING_VIOLATION,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    /* 先撤端点：之后的提交一律 DEVICE_NOT_READY。 */
    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    Adapter->CompletionRoutine = 0;
    Adapter->EndpointAttached = FALSE;
    Adapter->CurrentSessionId = 0;
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    /* 失败的建盘回滚可能在 ConfigureUnit 之后直接 Detach：这里冷拔单元，
       完成所有挂起的 watch（CANCELLED），但不发总线变化。挂起的
       PrepareReady 已由 KMDF 在回滚前以失败/取消完成。 */
    YdUnitTearDown(&Adapter->Unit, FALSE);

    YdEventCloseChannel(Adapter, STATUS_CANCELLED);

    endpoint->MiniportContext = (UINT64)(ULONG_PTR)Adapter;
    endpoint->SubmitRoutine = 0;

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, 88,
                     sizeof(YUMEDISK_CONTROL_ENDPOINT));
}

/* ------------------------------------------------------------------ */
/* 同步命令                                                             */
/* ------------------------------------------------------------------ */

static
VOID
YdHandleConfigureUnit(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_CONFIGURE_UNIT *configure;
    NTSTATUS status;

    if ((PayloadLength != sizeof(YUMEDISK_CONFIGURE_UNIT)) ||
        (Message->Header.Size <
         YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CONFIGURE_UNIT)) ||
        (Message->Header.DiskHandle != YD_TARGET_ID)) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    configure = (const YUMEDISK_CONFIGURE_UNIT *)Message->Payload;
    status = YdUnitConfigure(Adapter, configure);
    if (NT_SUCCESS(status)) {
        /*
         * ConfigureUnit 只进入 Preparing。PrepareReady 由 HwInitialize 创建的
         * 常驻 worker 发出；这里只置位唤醒，不在控制命令栈里建线程或等 mutex。
         */
        status = YdUnitRequestPrepare(Adapter);
        if (!NT_SUCCESS(status)) {
            YdUnitTearDown(&Adapter->Unit, FALSE);
        }
    }

    YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

NTSTATUS
YdUnitRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_REMOVE_UNIT *remove;

    if ((PayloadLength != sizeof(YUMEDISK_REMOVE_UNIT)) ||
        (Message->Header.DiskHandle != YD_TARGET_ID)) {
        return STATUS_INVALID_PARAMETER;
    }

    remove = (const YUMEDISK_REMOVE_UNIT *)Message->Payload;
    if (remove->Flags != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    /* 冷拔：关门、取消读写与槽、停单元、清视图、发总线变化，
       并以 CANCELLED 完成 UnitWatch。创建方回滚时已经先把挂起的
       PrepareReady 以失败/取消完成，这里不重复等待它。 */
    YdUnitTearDown(&Adapter->Unit, TRUE);
    return STATUS_SUCCESS;
}

static
VOID
YdHandleRemoveUnit(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    NTSTATUS status;

    status = YdUnitRemove(Adapter, Message, PayloadLength);
    YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

static
VOID
YdHandleStopResponse(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG PayloadLength)
{
    const YUMEDISK_STOP_RESPONSE *response;
    YD_UNIT *unit = &Adapter->Unit;
    KIRQL oldIrql;
    BOOLEAN accepted = FALSE;

    if ((PayloadLength != sizeof(YUMEDISK_STOP_RESPONSE)) ||
        (Message->Header.DiskHandle != YD_TARGET_ID)) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    response = (const YUMEDISK_STOP_RESPONSE *)Message->Payload;

    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    if (unit->StopAckWaiting && (response->Attempt == unit->StopAttempt)) {
        unit->StopAckWaiting = FALSE;
        unit->StopAckStatus = (NTSTATUS)response->Status;
        accepted = TRUE;
    }
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (!accepted) {
        /* 不在等待窗口 / attempt 不匹配：不改任何状态。 */
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    KeSetEvent(&unit->StopAckEvent, IO_NO_INCREMENT, FALSE);

    YdRespondMessage(Adapter, Srb, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE, 0);
}

static
VOID
YdHandleNotifyDataChanged(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ ULONG PayloadLength,
    _In_ ULONG DiskHandle)
{
    STOR_ADDR_BTL8 address;

    if ((PayloadLength != 0) || (DiskHandle != YD_TARGET_ID)) {
        YdRespondMessage(Adapter, Srb, STATUS_INVALID_PARAMETER,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    if (!YdUnitIsPresent(&Adapter->Unit)) {
        YdRespondMessage(Adapter, Srb, STATUS_NOT_FOUND,
                         YUMEDISK_MESSAGE_BASE_SIZE, 0);
        return;
    }

    RtlZeroMemory(&address, sizeof(address));
    address.Type = STOR_ADDRESS_TYPE_BTL8;
    address.AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
    address.Path = (UCHAR)YD_ROOT_PATH_ID;
    address.Target = (UCHAR)YD_TARGET_ID;
    address.Lun = (UCHAR)YD_ROOT_LUN;

    StorPortAsyncNotificationDetected(Adapter->StorPortHandle,
                                      (PSTOR_ADDRESS)&address,
                                      RAID_ASYNC_NOTIFY_FLAG_MEDIA_STATUS);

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
    case YumeDiskCommandAttachControl:
    case YumeDiskCommandDetachControl:
        return FALSE;
    default:
        return TRUE;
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
    ULONG available;
    ULONG command;
    NTSTATUS status;

    if ((Srb->DataBuffer == NULL) ||
        (Srb->DataTransferLength < YD_IOCTL_HEADER_SIZE + YD_MIN_MESSAGE_SIZE)) {
        YdIoctlInvalid(Adapter, Srb);
        return TRUE;
    }

    ioctl = (PSRB_IO_CONTROL)Srb->DataBuffer;

    if (ioctl->HeaderLength != YD_IOCTL_HEADER_SIZE) {
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    if (!RtlEqualMemory(ioctl->Signature, YUMEDISK_MINIPORT_SIGNATURE, 7)) {
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    /*
     * 无回绕减法：先保证传输长度容得下 IOCTL 头，再用剩余长度限制
     * ioctl->Length，避免 Length 接近 MAXULONG 时把加法绕回。
     */
    available = Srb->DataTransferLength - YD_IOCTL_HEADER_SIZE;
    if ((ioctl->Length < YD_MIN_MESSAGE_SIZE) ||
        (ioctl->Length > available)) {
        message = YdIoctlMessage(Srb);
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    message = YdIoctlMessage(Srb);

    status = YdValidateHeader(message, ioctl->Length, &payloadLength);
    if (!NT_SUCCESS(status)) {
        message->Header.Status = STATUS_REVISION_MISMATCH;
        YdIoctlComplete(Adapter, Srb, STATUS_REVISION_MISMATCH, YD_MIN_MESSAGE_SIZE);
        return TRUE;
    }

    command = message->Header.Command;

    if (YdCommandNeedsSession(command)) {
        status = YdSessionCheck(Adapter, message->Header.SessionId);
        if (!NT_SUCCESS(status)) {
            YdRespondMessage(Adapter, Srb, status, YUMEDISK_MESSAGE_BASE_SIZE, 0);
            return TRUE;
        }
    }

    switch (command) {
    case YumeDiskCommandAttachControl:
        YdHandleAttachControl(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandDetachControl:
        YdHandleDetachControl(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandConfigureUnit:
        YdHandleConfigureUnit(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandRemoveUnit:
        YdHandleRemoveUnit(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandStopResponse:
        YdHandleStopResponse(Adapter, Srb, message, payloadLength);
        break;

    case YumeDiskCommandNotifyDataChanged:
        YdHandleNotifyDataChanged(Adapter, Srb, payloadLength,
                                  message->Header.DiskHandle);
        break;

    default:
        YdIoctlComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST, 0);
        break;
    }

    return TRUE;
}
