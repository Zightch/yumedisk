/*++
    adapter/adapter.c - adapter 生命周期、PnP、能力与系统移除。

    能力位照 2026-12-07-driver-protocol-contract.md §8.5：
      Removable = 1、SurpriseRemovalOK = 0、EjectSupported = 0、RawDeviceOK = 1、
      SilentInstall = 1，其余 0。
--*/

#include "../core/defs.h"

NTSTATUS
YdAdapterStart(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ PVOID StorPortHandle)
{
    ULONG index;
    NTSTATUS status;

    YD_TRACE_ON("ADPSTART:enter");

    RtlZeroMemory(Adapter, sizeof(*Adapter));
    Adapter->StorPortHandle = StorPortHandle;

    KeInitializeSpinLock(&Adapter->AdapterLock);
    KeInitializeSpinLock(&Adapter->SessionLock);

    InitializeListHead(&Adapter->JobList);
    Adapter->CurrentJob = NULL;
    InitializeListHead(&Adapter->FlushList);
    Adapter->CurrentSessionId = 0;
    Adapter->EndpointAttached = FALSE;
    Adapter->EndpointClosing = FALSE;
    Adapter->CompletionRoutine = 0;
    YdEventInitChannel(Adapter);
    InterlockedExchange64(&Adapter->NextEventId, 0);

    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YD_TARGET *target = &Adapter->Targets[index];

        RtlZeroMemory(target, sizeof(*target));
        target->Adapter = Adapter;
        target->Index = index;
        KeInitializeSpinLock(&target->Lock);
        KeInitializeEvent(&target->EjectAckEvent, SynchronizationEvent, FALSE);
        target->Lifecycle = YdLifecycleEmpty;

        /* 两块模块的私有状态由各模块自己初始化。 */
        YdDataInit(target);
        YdMediaInit(target);
    }

    status = YdControllerStart(Adapter);
    if (!NT_SUCCESS(status)) {
        YD_TRACE_ARG("ADPSTART:ctl-fail", status);
        return status;
    }
    YD_TRACE_ON("ADPSTART:ctl-ok");

    status = YdFlushStart(Adapter);
    if (!NT_SUCCESS(status)) {
        YdControllerStop(Adapter);
        return status;
    }
    YD_TRACE_ON("ADPSTART:flush-ok");

    Adapter->Initialized = TRUE;
    YD_TRACE_ON("ADPSTART:ok");
    return STATUS_SUCCESS;
}

VOID
YdAdapterStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    ULONG index;

    YD_TRACE_ARG("ADPSTOP:enter", Adapter->Initialized);

    if (!Adapter->Initialized) {
        return;
    }
    Adapter->Initialized = FALSE;

    /* 先关受理：Stop 置位后控制器线程退出，新提交一律 DELETE_PENDING。
       当前作业与排队的作业留到 YdControllerStop 里按取消完成。 */
    InterlockedExchange(&Adapter->Stop, 1);
    YdControllerKickQueue(Adapter);

    /* 媒体 worker 是 flush 排空谓词的推进方之一，先收掉它。 */
    for (index = 0; index < YD_MAX_TARGETS; index++) {
        YdMediaStop(&Adapter->Targets[index]);
    }
    YD_TRACE_ON("ADPSTOP:media");

    /* flush worker 可能还持有弹出作业：先于控制器收掉，保证它不再写作业。 */
    YdFlushStop(Adapter);
    YD_TRACE_ON("ADPSTOP:flush");

    YdControllerStop(Adapter);
    YD_TRACE_ON("ADPSTOP:controller");

    /* 卸载：不再走拆除编排，直接结算数据面的在飞对象。 */
    YdDataSweepAll(Adapter, STATUS_CANCELLED);
    YD_TRACE_ON("ADPSTOP:sweep");

    /* 会话事件通道：完成挂起提交、丢弃未交付记录、清所有 TargetRemovedPending。 */
    YdEventCloseChannel(Adapter, STATUS_CANCELLED);
    YD_TRACE_ON("ADPSTOP:events");

    YD_TRACE_ON("ADPSTOP:exit");
}

VOID
YdAdapterBusChange(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId)
{
    StorPortNotification(BusChangeDetected,
                         Adapter->StorPortHandle,
                         YD_ROOT_PATH_ID,
                         TargetId,
                         YD_ROOT_LUN);
}

/* ------------------------------------------------------------------ */
/* 能力                                                                */
/* ------------------------------------------------------------------ */

static
VOID
YdFillCapabilities(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSTOR_DEVICE_CAPABILITIES_EX caps;

    if ((Srb->DataBuffer == NULL) ||
        (Srb->DataTransferLength < sizeof(STOR_DEVICE_CAPABILITIES_EX))) {
        SrbSetSrbStatus(Srb, SRB_STATUS_INVALID_REQUEST);
        SrbSetScsiStatus(Srb, 0x00);
        return;
    }

    caps = (PSTOR_DEVICE_CAPABILITIES_EX)Srb->DataBuffer;
    RtlZeroMemory(caps, sizeof(*caps));

    caps->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
    caps->Size = sizeof(STOR_DEVICE_CAPABILITIES_EX);
    caps->SilentInstall = 1;
    caps->RawDeviceOK = 1;
    caps->Removable = 1;
    caps->SurpriseRemovalOK = 0;
    caps->EjectSupported = 0;
    caps->NoDisplayInUI = 0;

    SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
    SrbSetScsiStatus(Srb, 0x00);
}

/* ------------------------------------------------------------------ */
/* 系统移除                                                             */
/* ------------------------------------------------------------------ */

NTSTATUS
YdAdapterSystemRemove(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ ULONG TargetId,
    _In_ BOOLEAN Surprise)
{
    YD_JOB *job;
    NTSTATUS result;

    UNREFERENCED_PARAMETER(Surprise);

    /* HwUnitControl（ScsiUnitRemove / ScsiUnitSurpriseRemoval）的唯一返回码是
       Successful / Unsuccessful，没有 BUSY。所以这条系统侧受理保留“无条件
       排队 + 等作业完成”的语义，是 PnP SRB“队列非空回 BUSY”规则的例外；
       调用方本来就等在 HwUnitControl 里，队列延迟就是它自己的延迟。 */

    if (TargetId > YD_MAX_USABLE_TARGET) {
        return STATUS_INVALID_PARAMETER;
    }

    job = YdJobAllocate(Adapter);
    if (job == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(job, sizeof(*job));
    job->Kind = YdJobSystemRemove;
    job->TargetId = TargetId;
    job->SessionId = 0;
    job->Result = STATUS_SUCCESS;
    job->WaitForCompletion = TRUE;
    KeInitializeEvent(&job->DoneEvent, NotificationEvent, FALSE);

    result = YdControllerSubmitJob(Adapter, job);
    if (!NT_SUCCESS(result)) {
        YdJobFree(Adapter, job);
        return result;
    }

    /* 等的是自己的控制器 worker 执行完这个作业。 */
    YD_TRACE_ARG("SYSRM:wait", TargetId);
    KeWaitForSingleObject(&job->DoneEvent, Executive, KernelMode, FALSE, NULL);
    result = job->Result;
    YD_TRACE_ARG("SYSRM:done", result);
    YdJobFree(Adapter, job);

    return result;
}

/* ------------------------------------------------------------------ */
/* PnP                                                                 */
/* ------------------------------------------------------------------ */

BOOLEAN
YdAdapterPnp(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ BOOLEAN UnitRequest,
    _In_ ULONG TargetId)
{
    STOR_PNP_ACTION action;
    ULONG flags;

    if (!YdSrbGetPnpAction(Srb, &action, &flags)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }

    YD_TRACE_ARG2(UnitRequest ? "PNP:unit" : "PNP:adapter", action, TargetId);

    if (!UnitRequest) {
        switch (action) {
        case StorQueryCapabilities:
            YdFillCapabilities(Srb);
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
            break;

        case StorStartDevice:
        case StorRemoveDevice:
        case StorStopDevice:
        case StorSurpriseRemoval:
        case StorQueryResourceRequirements:
        case StorFilterResourceRequirements:
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
            break;

        default:
            YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
            break;
        }
        YD_TRACE_ARG2("PNP:a-exit", action, SrbGetSrbStatus(Srb));
        return TRUE;
    }

    switch (action) {
    case StorQueryCapabilities:
        YdFillCapabilities(Srb);
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        break;

    case StorStartDevice:
        YdStateSetSystemConfirmed(&Adapter->Targets[TargetId]);
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        break;

    case StorRemoveDevice:
    case StorSurpriseRemoval:
    case StorStopDevice:
    {
        YD_JOB *job;
        NTSTATUS status;

        job = YdJobAllocate(Adapter);
        if (job == NULL) {
            YdSrbComplete(Adapter, Srb, STATUS_INSUFFICIENT_RESOURCES);
            break;
        }

        RtlZeroMemory(job, sizeof(*job));
        job->Kind = YdJobSystemRemove;
        job->TargetId = TargetId;
        job->SessionId = 0;
        job->Result = STATUS_SUCCESS;
        job->Srb = Srb;

        /* 系统侧受理：队列非空回 BUSY 让端口重试，不能把 PnP SRB 挂在
           别的 target 的慢作业（建盘 / 弹出 5+3 秒）后面。 */
        status = YdControllerSubmitIfIdle(Adapter, job);
        if (status != STATUS_SUCCESS) {
            YdJobFree(Adapter, job);
            if (status == STATUS_DEVICE_BUSY) {
                YD_TRACE_ARG2("PNP:busy", action, TargetId);
                SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
                SrbSetScsiStatus(Srb, 0x00);
                StorPortNotification(RequestComplete, Adapter->StorPortHandle, Srb);
            } else {
                /* 控制器已停止（卸载中）：SRB 就地失败。 */
                YdSrbComplete(Adapter, Srb, status);
            }
            break;
        }

        YD_TRACE_ARG2("PNP:queued", action, TargetId);
        break;
    }

    default:
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        break;
    }

    YD_TRACE_ARG2("PNP:u-exit", action, SrbGetSrbStatus(Srb));
    return TRUE;
}

SCSI_UNIT_CONTROL_STATUS
YdAdapterUnitControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    switch (ControlType) {
    case ScsiQuerySupportedUnitControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;

        if (list == NULL) {
            return ScsiUnitControlUnsuccessful;
        }
        if (list->MaxControlType > (ULONG)ScsiQuerySupportedUnitControlTypes) {
            list->SupportedTypeList[ScsiQuerySupportedUnitControlTypes] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiUnitQueryBusType) {
            list->SupportedTypeList[ScsiUnitQueryBusType] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiUnitRemove) {
            list->SupportedTypeList[ScsiUnitRemove] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiUnitSurpriseRemoval) {
            list->SupportedTypeList[ScsiUnitSurpriseRemoval] = TRUE;
        }
        return ScsiUnitControlSuccess;
    }

    case ScsiUnitQueryBusType:
    {
        PSTOR_UNIT_CONTROL_QUERY_BUS_TYPE query =
            (PSTOR_UNIT_CONTROL_QUERY_BUS_TYPE)Parameters;

        if (query == NULL) {
            return ScsiUnitControlUnsuccessful;
        }
        query->BusType = BusTypeVirtual;
        return ScsiUnitControlSuccess;
    }

    case ScsiUnitRemove:
    case ScsiUnitSurpriseRemoval:
    {
        PSTOR_ADDR_BTL8 address = (PSTOR_ADDR_BTL8)Parameters;
        NTSTATUS status;

        if ((address == NULL) ||
            (address->Type != STOR_ADDRESS_TYPE_BTL8) ||
            (address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) ||
            (address->Path != YD_ROOT_PATH_ID) ||
            (address->Lun != YD_ROOT_LUN) ||
            (address->Target > YD_MAX_USABLE_TARGET)) {
            return ScsiUnitControlUnsuccessful;
        }

        status = YdAdapterSystemRemove(Adapter,
                                       address->Target,
                                       (BOOLEAN)(ControlType == ScsiUnitSurpriseRemoval));
        return NT_SUCCESS(status) ? ScsiUnitControlSuccess : ScsiUnitControlUnsuccessful;
    }

    default:
        return ScsiUnitControlNotSupported;
    }
}

SCSI_ADAPTER_CONTROL_STATUS
YdAdapterAdapterControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    UNREFERENCED_PARAMETER(Adapter);

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;

        if (list == NULL) {
            return ScsiAdapterControlUnsuccessful;
        }
        if (list->MaxControlType > (ULONG)ScsiQuerySupportedControlTypes) {
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiStopAdapter) {
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiRestartAdapter) {
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        if (list->MaxControlType > (ULONG)ScsiAdapterPrepareForBusReScan) {
            list->SupportedTypeList[ScsiAdapterPrepareForBusReScan] = TRUE;
        }
        return ScsiAdapterControlSuccess;
    }

    case ScsiStopAdapter:
    case ScsiRestartAdapter:
    case ScsiAdapterPrepareForBusReScan:
        return ScsiAdapterControlSuccess;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}
