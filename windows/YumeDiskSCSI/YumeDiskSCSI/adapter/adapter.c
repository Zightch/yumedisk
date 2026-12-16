/*++
    adapter/adapter.c - adapter 生命周期、PnP、能力与系统移除。

    能力位：Removable = 1、SurpriseRemovalOK = 0、EjectSupported = 0、
    RawDeviceOK = 1、SilentInstall = 1，其余 0。
--*/

#include "../control/control.h"
#include "../core/protocol.h"
#include "../queue/lifecycle/flush.h"
#include "../scsi/sense.h"
#include "../unit/unit.h"
#include "adapter.h"

NTSTATUS
YdAdapterStart(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ PVOID StorPortHandle)
{
    NTSTATUS status;

    RtlZeroMemory(Adapter, sizeof(*Adapter));
    Adapter->StorPortHandle = StorPortHandle;

    KeInitializeSpinLock(&Adapter->SessionLock);
    KeInitializeMutex(&Adapter->LifecycleMutex, 0);
    InterlockedExchange64(&Adapter->NextEventId, 0);

    Adapter->EndpointAttached = FALSE;
    Adapter->EndpointClosing = FALSE;

    YdUnitInit(&Adapter->Unit, Adapter);

    /*
     * PrepareReady worker 在 HwInitialize（PASSIVE）创建一次；ConfigureUnit
     * 只置位唤醒它，不在控制命令栈里建线程或等 mutex。
     */
    status = YdPrepareStart(Adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* page worker 是页路径单元自己的资源：ConfigureUnit 选 Page 时才创建，
       槽路径单元不建线程。 */

    status = YdFlushStart(Adapter);
    if (!NT_SUCCESS(status)) {
        YdPrepareStop(Adapter);
        return status;
    }

    Adapter->Initialized = TRUE;

    /*
     * 端点在启动上报里交出：从这里起 KMDF 可以在任意 PASSIVE 线程直连
     * SubmitRoutine。上报本身不再改变端点可用性，上报失败只是 KMDF 不知道
     * 这个端点，不会调用。
     */
    Adapter->EndpointAttached = TRUE;
    return STATUS_SUCCESS;
}

VOID
YdAdapterStop(
    _Inout_ YD_ADAPTER *Adapter)
{
    KIRQL oldIrql;

    if (!Adapter->Initialized) {
        return;
    }

    /* 第一步关端点闸门：之后所有直连入口返回 DELETE_PENDING。 */
    KeAcquireSpinLock(&Adapter->SessionLock, &oldIrql);
    Adapter->EndpointClosing = TRUE;
    Adapter->EndpointAttached = FALSE;
    KeReleaseSpinLock(&Adapter->SessionLock, oldIrql);

    Adapter->Initialized = FALSE;

    /* 先停 PrepareReady 线程：它可能还在等 KMDF 完成挂起的 IOCTL。 */
    YdPrepareStop(Adapter);

    /* 先收 worker；它在退出前会把队列里的 SRB 以 CANCELLED 完成。 */
    YdFlushStop(Adapter);

    /* 冷拔单元：停 page worker、清数据面、解映射、完成挂起的 UnitWatch
       （CANCELLED）。page worker 在单元拆除里退出，之后才允许解映射。 */
    YdUnitTearDown(&Adapter->Unit, FALSE);
}

VOID
YdAdapterBusChange(
    _Inout_ YD_ADAPTER *Adapter)
{
    StorPortNotification(BusChangeDetected,
                         Adapter->StorPortHandle,
                         YD_ROOT_PATH_ID,
                         YD_TARGET_ID,
                         YD_ROOT_LUN);
}

/*
 * 启动结果反向上报。总线（父设备）只做匹配与 settle，不回打本适配器，
 * 所以这里可以同步等待：不会和本适配器自己的启动串行化。
 * 失败也要报，否则 KMDF 只能在 PnP devnode 上等终态。
 */
NTSTATUS
YdReportAdapterState(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ NTSTATUS Status)
{
    PWSTR links = NULL;
    PWSTR current;
    PVOID fdo = NULL;
    PVOID pdo = NULL;
    PVOID lower = NULL;
    UNICODE_STRING name;
    YUMEDISK_ADAPTER_STATE state;
    NTSTATUS callStatus = STATUS_NOT_FOUND;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    StorPortGetDeviceObjects(Adapter, &fdo, &pdo, &lower);
    if ((fdo == NULL) || (pdo == NULL)) {
        return STATUS_NO_SUCH_DEVICE;
    }

    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_YUMEDISK_BUS,
                                          NULL,
                                          0,
                                          &links)) ||
        (links == NULL)) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&state, sizeof(state));
    state.Size = (ULONG)sizeof(state);
    state.Flags = NT_SUCCESS(Status) ? YUMEDISK_ADAPTER_STATE_FLAG_READY : 0;
    /* 首次上报发生在 HwInitialize 末尾，单元固定为 Creating。 */
    state.UnitState = (ULONG)YumeDiskUnitCreating;
    state.VersionBe = YUMEDISK_COMPONENT_VERSION_BE;
    state.Status = (LONG)Status;
    state.AdapterFdo = (ULONGLONG)(ULONG_PTR)fdo;
    state.PhysicalPdo = (ULONGLONG)(ULONG_PTR)pdo;
    /* 控制端点随成功的启动上报交出；CompletionRoutine 由 KMDF 在每次提交时传入。 */
    if (NT_SUCCESS(Status)) {
        state.Endpoint.Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
        state.Endpoint.Size = (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT);
        state.Endpoint.MiniportContext = (UINT64)(ULONG_PTR)Adapter;
        state.Endpoint.SubmitRoutine = (UINT64)(ULONG_PTR)&YdControlSubmit;
    }

    /* 内核队列只对真正拥有这个 PDO 的总线成功，其它总线回 NOT_FOUND。 */
    for (current = links; *current != L'\0'; ) {
        PFILE_OBJECT fileObject = NULL;
        PDEVICE_OBJECT busDevice = NULL;
        KEVENT event;
        IO_STATUS_BLOCK iosb;
        PIRP irp;

        RtlInitUnicodeString(&name, current);
        current += (name.Length / sizeof(WCHAR)) + 1;

        callStatus = IoGetDeviceObjectPointer(&name,
                                              FILE_READ_ATTRIBUTES,
                                              &fileObject,
                                              &busDevice);
        if (!NT_SUCCESS(callStatus) ||
            (fileObject == NULL) ||
            (busDevice == NULL)) {
            continue;
        }

        KeInitializeEvent(&event, NotificationEvent, FALSE);
        RtlZeroMemory(&iosb, sizeof(iosb));
        irp = IoBuildDeviceIoControlRequest(IOCTL_YUMEDISK_ADAPTER_STATE,
                                            busDevice,
                                            &state,
                                            sizeof(state),
                                            NULL,
                                            0,
                                            FALSE,
                                            &event,
                                            &iosb);
        if (irp != NULL) {
            callStatus = IoCallDriver(busDevice, irp);
            if (callStatus == STATUS_PENDING) {
                KeWaitForSingleObject(&event,
                                      Executive,
                                      KernelMode,
                                      FALSE,
                                      NULL);
                callStatus = iosb.Status;
            }
            /* IoBuildDeviceIoControlRequest 的 IRP 由 I/O 管理器完成并释放，
               调用方不得再 IoFreeIrp。 */
        } else {
            callStatus = STATUS_INSUFFICIENT_RESOURCES;
        }

        ObDereferenceObject(fileObject);

        if (NT_SUCCESS(callStatus)) {
            break;
        }
    }

    ExFreePool(links);
    return callStatus;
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
/* PnP                                                                 */
/* ------------------------------------------------------------------ */

BOOLEAN
YdAdapterPnp(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    STOR_PNP_ACTION action;
    ULONG flags;
    BOOLEAN unitRequest;

    if (!YdSrbGetPnpAction(Srb, &action, &flags)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        return TRUE;
    }

    unitRequest = ((flags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0);

    if (unitRequest && !YdSrbGetAddress(Srb)) {
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_PARAMETER);
        return TRUE;
    }

    if (!unitRequest) {
        switch (action) {
        case StorQueryCapabilities:
            YdFillCapabilities(Srb);
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
            break;

        case StorRemoveDevice:
        case StorStopDevice:
        case StorSurpriseRemoval:
            /* 适配器被停/移除：冷拔单元；资源由 HwFreeAdapterResources 收尾。 */
            YdUnitRemoveForPnp(&Adapter->Unit);
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
            break;

        case StorStartDevice:
        case StorQueryResourceRequirements:
        case StorFilterResourceRequirements:
            YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
            break;

        default:
            YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
            break;
        }
        return TRUE;
    }

    switch (action) {
    case StorQueryCapabilities:
        YdFillCapabilities(Srb);
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        break;

    case StorStartDevice:
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        break;

    case StorRemoveDevice:
    case StorStopDevice:
    case StorSurpriseRemoval:
        /* 系统侧移除：与 RemoveUnit 同一收尾，但发生在 PnP 上下文。 */
        YdUnitRemoveForPnp(&Adapter->Unit);
        YdSrbComplete(Adapter, Srb, STATUS_SUCCESS);
        break;

    default:
        YdSrbComplete(Adapter, Srb, STATUS_INVALID_DEVICE_REQUEST);
        break;
    }

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* UnitControl / AdapterControl                                        */
/* ------------------------------------------------------------------ */

SCSI_UNIT_CONTROL_STATUS
YdAdapterUnitControl(
    _Inout_ YD_ADAPTER *Adapter,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    switch (ControlType) {
    case ScsiQuerySupportedUnitControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list =
            (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;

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

        if ((address == NULL) ||
            (address->Type != STOR_ADDRESS_TYPE_BTL8) ||
            (address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) ||
            (address->Path != YD_ROOT_PATH_ID) ||
            (address->Target != YD_TARGET_ID) ||
            (address->Lun != YD_ROOT_LUN)) {
            return ScsiUnitControlUnsuccessful;
        }

        YdUnitRemoveForPnp(&Adapter->Unit);
        return ScsiUnitControlSuccess;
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
    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list =
            (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;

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
        /* Only fence new work. The PnP paths own permanent teardown. */
        InterlockedOr(&Adapter->PowerEpoch, 1);
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter:
    {
        LONG epoch = ReadAcquire(&Adapter->PowerEpoch);
        if (epoch & 1) {
            InterlockedCompareExchange(&Adapter->PowerEpoch, (LONG)((ULONG)epoch + 1u), epoch);
        }
        return ScsiAdapterControlSuccess;
    }
    case ScsiAdapterPrepareForBusReScan:
        return ScsiAdapterControlSuccess;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}
