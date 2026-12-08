/*++
    driver/main.c - StorPort miniport 入口。

    HwStorFindAdapter 设置传输与 SRB 形态（契约 §10.6）：
      MaximumTransferLength = 1 MiB、NumberOfPhysicalBreaks = 0x200、
      SrbType = STORAGE_REQUEST_BLOCK、MapBuffers = ALL、TaggedQueuing、
      MultipleRequestPerLu、AutoRequestSense、CachesData = FALSE、VirtualDevice = TRUE。
--*/

#include "../core/defs.h"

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
    YD_TRACE_INIT();
    init.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    /* StorPort 在调用 HwFindAdapter 之前就要把 miniport 的设备扩展准备好
       （FindAdapter 收到的就是这个缓冲区），所以尺寸必须在这里给出；
       只在 PORT_CONFIGURATION_INFORMATION 里改，等于让 StorPort 事后重分配。 */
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
    /* 虚拟 miniport。FULL_PNP_DEVICE_CAPABILITIES 是必须的：HwStorStartIo 里回答
       StorQueryCapabilities 时填的是 STOR_DEVICE_CAPABILITIES_EX，文档要求用了
       这个结构就必须在 FeatureSupport 里声明，否则 StorPort 按旧结构解释，只取
       Removable，其余字段不采用。 */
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

    YD_TRACE_ON("FIND:enter");

    /* 我们回答 ScsiUnitQueryBusType，文档要求同时声明
       StorportFeatureBusTypeUnitControl，否则 StorPort 不会把 unit control
       请求转给 HwStorUnitControl。 */
    {
        BOOLEAN featureList[StorportFeatureMax];

        RtlZeroMemory(featureList, sizeof(featureList));
        featureList[StorportFeatureBusTypeUnitControl] = TRUE;
        (VOID)StorPortSetFeatureList(DeviceExtension, StorportFeatureMax, featureList);
        (VOID)StorPortSetAdapterBusType(DeviceExtension, BusTypeVirtual);
    }

    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->MaximumNumberOfTargets = (UCHAR)YD_MAX_TARGETS;
    /* 只用 LUN 0（REPORT LUNS 也只回 LUN 0）。默认值是 SCSI_MAXIMUM_LOGICAL_UNITS
       即每 target 8 个 LUN；这里按实际能力声明成 1。 */
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    /* SynchronizationModel 默认半双工；入口按并发进入设计，所以显式要全双工。 */
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    ConfigInfo->AlignmentMask = FILE_QUAD_ALIGNMENT;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->MaximumTransferLength = YD_MAX_TRANSFER;
    ConfigInfo->NumberOfPhysicalBreaks = YD_PHYSICAL_BREAKS;
    /* TaggedQueuing / MultipleRequestPerLu / BufferAccessScsiPortControlled /
       AddressType / ScatterGather / Master / NumberOfAccessRanges / InitiatorBusId
       都不在这里设：前三者文档写明 miniport 不得改，其余 StorPort 自己维护。 */

    YD_TRACE_ARG2("FIND:found", ConfigInfo->MaximumTransferLength, ConfigInfo->MaximumNumberOfTargets);
    return SP_RETURN_FOUND;
}

static
BOOLEAN
YdHwInitialize(
    _In_ PVOID DeviceExtension)
{
    NTSTATUS status;

    YD_TRACE_ARG("INIT:enter", KeGetCurrentIrql());
    status = YdAdapterStart((YD_ADAPTER *)DeviceExtension, DeviceExtension);
    YD_TRACE_ARG("INIT:exit", status);

    return NT_SUCCESS(status);
}

static
BOOLEAN
YdHwStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)DeviceExtension;
    ULONG function = SrbGetSrbFunction((PSTORAGE_REQUEST_BLOCK)Srb);

    /* 数据面太密，只记非读写的那几类（PNP / FLUSH / RESET / IOCTL / 其他）。 */
    if (function != SRB_FUNCTION_EXECUTE_SCSI) {
        YD_TRACE_ARG2("STARTIO", function, ((PSTORAGE_REQUEST_BLOCK)Srb)->SrbLength);
    }

    (VOID)YdScsiStartIo(adapter, (PSTORAGE_REQUEST_BLOCK)Srb);

    if (function != SRB_FUNCTION_EXECUTE_SCSI) {
        YD_TRACE_ARG("STARTIO:ret", function);
    }

    /* 每笔 SRB 要么就地完成，要么交给队列 / worker。 */
    return TRUE;
}

static
BOOLEAN
YdHwResetBus(
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId)
{
    YD_ADAPTER *adapter = (YD_ADAPTER *)DeviceExtension;
    ULONG set[8];
    BOOLEAN done;

    UNREFERENCED_PARAMETER(PathId);

    YD_TRACE_ON("RESETBUS:enter");

    RtlFillMemory(set, sizeof(set), 0xFF);
    done = YdResetTargets(adapter, set, NULL);

    YD_TRACE_ARG("RESETBUS:exit", done);
    return done;
}

static
VOID
YdHwFreeAdapterResources(
    _In_ PVOID DeviceExtension)
{
    YD_TRACE_ON("FREE:enter");
    YdAdapterStop((YD_ADAPTER *)DeviceExtension);
    YD_TRACE_ON("FREE:exit");
    YD_TRACE_STOP();
}

static
SCSI_ADAPTER_CONTROL_STATUS
YdHwAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    SCSI_ADAPTER_CONTROL_STATUS result;

    result = YdAdapterAdapterControl((YD_ADAPTER *)DeviceExtension, ControlType, Parameters);
    YD_TRACE_ARG2("ADCTL", ControlType, result);
    return result;
}

static
SCSI_UNIT_CONTROL_STATUS
YdHwUnitControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    SCSI_UNIT_CONTROL_STATUS result;

    YD_TRACE_ARG("UCTL:enter", ControlType);
    result = YdAdapterUnitControl((YD_ADAPTER *)DeviceExtension, ControlType, Parameters);
    YD_TRACE_ARG2("UCTL:exit", ControlType, result);
    return result;
}
