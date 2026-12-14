/*++
    control/control.c - 直连控制命令处理器。

    KMDF 在子适配器启动上报里取得端点后，所有控制命令都通过
    control/endpoint.c 的 YdControlSubmit 同步调用这里。没有
    IOCTL_SCSI_MINIPORT 命令分发，也没有 StorPort 应答缓冲。

    命令：ConfigureUnit(40)、RemoveUnit(41)、DetachControl(31)、
    StopResponse(34)、NotifyDataChanged(7)。改变单元生命周期的入口
    （Configure/Remove/StopResponse）先取 Adapter->LifecycleMutex。
--*/

#include "../core/defs.h"

/* 每条命令自己校验头与载荷：调用方已通过端点与会话闸门。 */
static
NTSTATUS
YdCommandPayload(
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ ULONG ExpectedPayload,
    _Out_ PULONG PayloadLength)
{
    NTSTATUS status;

    status = YdValidateHeader(Message, MessageSize, PayloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if ((*PayloadLength != ExpectedPayload) ||
        ((ULONG)Message->Header.Size < YD_MESSAGE_BASE + ExpectedPayload)) {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
YdConfigureUnit(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    const YUMEDISK_CONFIGURE_UNIT *configure;
    ULONG payloadLength = 0;
    NTSTATUS status;

    status = YdCommandPayload(Message,
                              MessageSize,
                              (ULONG)sizeof(YUMEDISK_CONFIGURE_UNIT),
                              &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    configure = (const YUMEDISK_CONFIGURE_UNIT *)Message->Payload;

    status = YdUnitConfigure(Adapter, configure);
    if (NT_SUCCESS(status)) {
        /*
         * ConfigureUnit 只进入 Preparing。PrepareReady 由 HwInitialize 创建的
         * 常驻 worker 发出；这里只置位唤醒，不在命令栈里建线程或等 mutex。
         */
        status = YdUnitRequestPrepare(Adapter);
        if (!NT_SUCCESS(status)) {
            YdUnitTearDown(&Adapter->Unit, FALSE);
        }
    }

    return status;
}

NTSTATUS
YdUnitRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    const YUMEDISK_REMOVE_UNIT *remove;
    ULONG payloadLength = 0;
    NTSTATUS status;

    status = YdCommandPayload(Message,
                              MessageSize,
                              (ULONG)sizeof(YUMEDISK_REMOVE_UNIT),
                              &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    remove = (const YUMEDISK_REMOVE_UNIT *)Message->Payload;
    if (remove->Flags != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * 冷拔：关门、取消读写与槽、停单元、清视图、发总线变化，并以 CANCELLED
     * 完成 UnitWatch。创建方回滚时已经先把挂起的 PrepareReady 以失败/取消
     * 完成，这里不重复等待它。直连入口先取生命周期锁。
     */
    KeWaitForSingleObject(&Adapter->LifecycleMutex,
                          Executive,
                          KernelMode,
                          FALSE,
                          NULL);
    YdUnitTearDownLocked(&Adapter->Unit, TRUE);
    KeReleaseMutex(&Adapter->LifecycleMutex, FALSE);

    return STATUS_SUCCESS;
}

NTSTATUS
YdDetachControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    const YUMEDISK_CONTROL_ENDPOINT *endpoint;
    ULONG payloadLength = 0;
    KIRQL oldIrql;
    BOOLEAN attached;
    NTSTATUS status;

    status = YdCommandPayload(Message,
                              MessageSize,
                              (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT),
                              &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    endpoint = (const YUMEDISK_CONTROL_ENDPOINT *)Message->Payload;
    if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
        (endpoint->Size != (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT))) {
        return STATUS_REVISION_MISMATCH;
    }

    /*
     * 撤端点：之后的提交一律 DEVICE_NOT_READY。单元拆除由 RemoveUnit/PnP/
     * 适配器停止负责，这里只关闭 SCSI 事件通道并完成挂起提交，让 KMDF 在
     * 释放 storport 设备对象引用之前收回事件缓冲。
     */
    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    attached = Adapter->EndpointAttached;
    Adapter->EndpointAttached = FALSE;
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    if (attached) {
        YdEventCloseChannel(Adapter, STATUS_CANCELLED);
    }

    return STATUS_SUCCESS;
}

NTSTATUS
YdStopResponse(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    const YUMEDISK_STOP_RESPONSE *response;
    YD_UNIT *unit = &Adapter->Unit;
    ULONG payloadLength = 0;
    KIRQL oldIrql;
    BOOLEAN accepted = FALSE;
    NTSTATUS status;

    status = YdCommandPayload(Message,
                              MessageSize,
                              (ULONG)sizeof(YUMEDISK_STOP_RESPONSE),
                              &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    response = (const YUMEDISK_STOP_RESPONSE *)Message->Payload;

    /*
     * 不取 LifecycleMutex：拆除路径在持有它的时候要等 flush 作业退出，而弹出
     * 作业正是在这里等 ack，取锁就成环。拆除置 Removing 时会在单元锁里清
     * StopAckWaiting，所以迟到的 ack 自然落到下面的拒绝分支，不需要互斥。
     */
    KeAcquireSpinLock(&unit->Lock, &oldIrql);
    if (unit->StopAckWaiting && (response->Attempt == unit->StopAttempt)) {
        unit->StopAckWaiting = FALSE;
        /*
         * 线协议只允许 0 或负 NTSTATUS。正值在 NT_SUCCESS 下算成功，会把
         * 应用报告的失败当接管成功继续拆设备；这里归一成协议错误，让弹出
         * 按失败收口、设备保留。负值原样保留，作为弹出失败的状态。
         */
        if (response->Status == 0) {
            unit->StopAckStatus = STATUS_SUCCESS;
        } else if (response->Status < 0) {
            unit->StopAckStatus = (NTSTATUS)response->Status;
        } else {
            unit->StopAckStatus = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        accepted = TRUE;
    }
    KeReleaseSpinLock(&unit->Lock, oldIrql);

    if (!accepted) {
        /* 不在等待窗口 / attempt 不匹配：不改任何状态。 */
        return STATUS_INVALID_PARAMETER;
    }

    KeSetEvent(&unit->StopAckEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS
YdNotifyDataChanged(
    _Inout_ YD_ADAPTER *Adapter,
    _In_reads_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize)
{
    STOR_ADDR_BTL8 address;
    ULONG payloadLength = 0;
    NTSTATUS status;

    status = YdCommandPayload(Message, MessageSize, 0, &payloadLength);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (Message->Header.DiskHandle != YD_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!YdUnitIsPresent(&Adapter->Unit)) {
        return STATUS_NOT_FOUND;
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

    return STATUS_SUCCESS;
}
