/*++
    driver/main.c - StorPort miniport 入口。

    每实例一块盘：NumberOfBuses = 1、MaximumNumberOfTargets = 1、
    MaximumNumberOfLogicalUnits = 1，即 bus0/target0/lun0。
--*/

#include "../adapter/adapter.h"
#include "../scsi/commands.h"

#define YD_PHYSICAL_BREAKS      0x200UL

static
ULONG
YdHwFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PVOID LowerDevice,
    _In_z_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Again);

static
BOOLEAN
YdHwInitialize(
    _In_ PVOID DeviceExtension);

static
BOOLEAN
YdHwStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb);

static
BOOLEAN
YdHwResetBus(
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId);

static
VOID
YdHwFreeAdapterResources(
    _In_ PVOID DeviceExtension);

static
SCSI_ADAPTER_CONTROL_STATUS
YdHwAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);

static
SCSI_UNIT_CONTROL_STATUS
YdHwUnitControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters);

ULONG
DriverEntry(
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA init;

    RtlZeroMemory(&init, sizeof(init));
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    /* StorPort 在 HwFindAdapter 之前就要准备好设备扩展。 */
    init.DeviceExtensionSize = sizeof(YD_ADAPTER);
    init.HwFindAdapter = (PVOID)YdHwFindAdapter;
    init.HwInitialize = YdHwInitialize;
    init.HwStartIo = YdHwStartIo;
    init.HwResetBus = YdHwResetBus;
    init.HwFreeAdapterResources = YdHwFreeAdapterResources;
    init.HwAdapterControl = YdHwAdapterControl;
    init.HwUnitControl = YdHwUnitControl;
    init.AutoRequestSense = TRUE;
    init.AdapterInterfaceType = Internal;
    /* 虚拟 miniport；回答 StorQueryCapabilities 时填 STOR_DEVICE_CAPABILITIES_EX，
       必须声明 FULL_PNP_DEVICE_CAPABILITIES。磁盘对象的显示名由 KMDF 应用
       CreateDisk 里的友好名称；vendor/product 只是系统没拿到名字时的回退。 */
    init.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT |
                          STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES;

    return StorPortInitialize(DriverObject, RegistryPath, &init, NULL);
}

static
ULONG
YdHwFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PVOID LowerDevice,
    _In_z_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Again)
{
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Again);

    /* 回答 ScsiUnitQueryBusType 需要声明 StorportFeatureBusTypeUnitControl。 */
    {
        BOOLEAN featureList[StorportFeatureMax];

        RtlZeroMemory(featureList, sizeof(featureList));
        featureList[StorportFeatureBusTypeUnitControl] = TRUE;
        (VOID)StorPortSetFeatureList(DeviceExtension, StorportFeatureMax, featureList);
        (VOID)StorPortSetAdapterBusType(DeviceExtension, BusTypeVirtual);
    }

    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = (UCHAR)1;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    ConfigInfo->AlignmentMask = FILE_QUAD_ALIGNMENT;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->MaximumTransferLength = YD_MAX_TRANSFER;
    ConfigInfo->NumberOfPhysicalBreaks = YD_PHYSICAL_BREAKS;

    return SP_RETURN_FOUND;
}

static
BOOLEAN
YdHwInitialize(
    _In_ PVOID DeviceExtension)
{
    NTSTATUS status;

    status = YdAdapterStart((YD_ADAPTER *)DeviceExtension, DeviceExtension);

    /* A live adapter without a parent endpoint cannot accept a unit. */
    if (!NT_SUCCESS(YdReportAdapterState((YD_ADAPTER *)DeviceExtension, status)) &&
        NT_SUCCESS(status)) {
        YdAdapterStop((YD_ADAPTER *)DeviceExtension);
        return FALSE;
    }

    return NT_SUCCESS(status);
}

static
BOOLEAN
YdHwStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb)
{
    (VOID)YdScsiStartIo((YD_ADAPTER *)DeviceExtension,
                        (PSTORAGE_REQUEST_BLOCK)Srb);

    /* 每笔 SRB 要么就地完成，要么交给队列 / worker。 */
    return TRUE;
}

static
BOOLEAN
YdHwResetBus(
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);

    /* reset 是端口对慢链路的提示，不是取消健康写的理由。 */
    return TRUE;
}

static
VOID
YdHwFreeAdapterResources(
    _In_ PVOID DeviceExtension)
{
    YdAdapterStop((YD_ADAPTER *)DeviceExtension);
}

static
SCSI_ADAPTER_CONTROL_STATUS
YdHwAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    return YdAdapterAdapterControl((YD_ADAPTER *)DeviceExtension,
                                   ControlType,
                                   Parameters);
}

static
SCSI_UNIT_CONTROL_STATUS
YdHwUnitControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    return YdAdapterUnitControl((YD_ADAPTER *)DeviceExtension,
                                ControlType,
                                Parameters);
}
