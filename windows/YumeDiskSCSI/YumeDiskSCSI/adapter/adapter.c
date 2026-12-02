#include "adapter.h"
#include <ntddstor.h>

#include "..\queue\lifecycle\lifecycle.h"
#include "..\media\media.h"

#pragma warning(disable: 4100)
#pragma warning(disable: 4189)

static
VOID
DiskFreeAdapterResources(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    DiskShutdownMediaWorker(extension);
    DiskShutdownFlushWorker(extension);
    DiskCompleteAllPending(DeviceExtension, STATUS_DEVICE_DOES_NOT_EXIST);
    DiskFreeQueuedState(DeviceExtension);

    for (index = 0; index < extension->MaxTargets; ++index) {
        DiskResetDiskStorage(&extension->Disk[index]);
    }
}

static
BOOLEAN
DiskExtractTargetId(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _Out_ UCHAR* TargetId
)
{
    PUCHAR base;
    PSTOR_ADDRESS address;
    PSTOR_ADDR_BTL8 btl8;

    *TargetId = 0;
    /* AddressOffset == 0 表示 SRB 没有携带 target 地址，不是 target 0。
       提取函数只回答“有没有可用的 BTL8 target 地址”；无地址或地址非法都
       返回 FALSE，由调用方按自己的边界语义决定是拒绝还是按总线级处理。 */
    if (Srb->AddressOffset == 0 ||
        Srb->AddressOffset >= Srb->SrbLength) {
        return FALSE;
    }

    base = (PUCHAR)Srb;
    address = (PSTOR_ADDRESS)(base + Srb->AddressOffset);
    if (address->Type != STOR_ADDRESS_TYPE_BTL8 ||
        address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) {
        return FALSE;
    }

    btl8 = (PSTOR_ADDR_BTL8)address;
    if (btl8->Path != 0 || btl8->Lun != 0) {
        return FALSE;
    }

    *TargetId = btl8->Target;
    return TRUE;
}

static
VOID
DiskFillQueryCapabilities(
    _In_ PDEVICE_CONTEXT Extension,
    _In_opt_ PVOID DataBuffer,
    _In_ ULONG DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    UNREFERENCED_PARAMETER(Extension);

    *SrbStatus = SRB_STATUS_SUCCESS;
    if (DataBuffer == NULL ||
        DataTransferLength < sizeof(STOR_DEVICE_CAPABILITIES)) {
        *SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return;
    }

    /* Removable 让 PnP 把 removal policy 抬到有序移除，SafeRemovalRequired
       随之为 True，任务栏出现“安全删除硬件”入口。INQUIRY 里
       RemovableMedia=TRUE 是让 classpnp 把系统弹出请求翻译成
       START STOP UNIT(LoEj=1)。这里不声明 EjectSupported：声明后系统对
       “安全删除”走 eject 介质语义（IRP_MN_EJECT），卷上还有打开的文件也
       照常弹出，拿不到“磁盘正在使用中”的拒绝；不声明时走 query-remove +
       remove，由系统判定占用并返回 veto。系统侧“弹出介质”命令
       （IOCTL_STORAGE_EJECT_MEDIA）不依赖该位，驱动仍能收到 START STOP
       UNIT(LoEj=1)。 */
    if (DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES_EX)) {
        PSTOR_DEVICE_CAPABILITIES_EX capabilitiesEx;

        capabilitiesEx = (PSTOR_DEVICE_CAPABILITIES_EX)DataBuffer;
        RtlZeroMemory(capabilitiesEx, sizeof(*capabilitiesEx));
        capabilitiesEx->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
        capabilitiesEx->Size = (USHORT)sizeof(*capabilitiesEx);
        capabilitiesEx->SilentInstall = 1;
        capabilitiesEx->RawDeviceOK = 1;
        capabilitiesEx->Removable = 1;
        capabilitiesEx->SurpriseRemovalOK = 0;
        /* 不声明可弹出：声明 EjectSupported 后系统对“安全删除”走 eject 介质
           语义（IRP_MN_EJECT），卷上还有打开的文件也照常弹出，拿不到
           “磁盘正在使用中”的拒绝；不声明时走 query-remove + remove，由系统
           判定占用并返回 veto。系统侧“弹出介质”命令（IOCTL_STORAGE_EJECT_MEDIA）
           不依赖该位，驱动仍能收到 START STOP UNIT(LoEj=1)。 */
        capabilitiesEx->EjectSupported = 0;
        capabilitiesEx->NoDisplayInUI = 0;
        return;
    }

    {
        PSTOR_DEVICE_CAPABILITIES capabilities;

        capabilities = (PSTOR_DEVICE_CAPABILITIES)DataBuffer;
        RtlZeroMemory(capabilities, sizeof(*capabilities));
        capabilities->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
        capabilities->SilentInstall = 1;
        capabilities->Removable = 1;
        capabilities->EjectSupported = 0;
        capabilities->SurpriseRemovalOK = 0;
        capabilities->NoDisplayInUI = 0;
    }
}

static
BOOLEAN
DiskHandleAdapterPnpRequest(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ PSRBEX_DATA_PNP Pnp
)
{
    Srb->SrbStatus = SRB_STATUS_SUCCESS;

    switch (Pnp->PnPAction) {
    case StorQueryCapabilities:
        DiskFillQueryCapabilities(
            (PDEVICE_CONTEXT)DeviceExtension,
            Srb->DataBuffer,
            Srb->DataTransferLength,
            &Srb->SrbStatus);
        break;
    case StorRemoveDevice:
    case StorSurpriseRemoval:
    case StorStartDevice:
    case StorStopDevice:
    case StorQueryResourceRequirements:
    case StorFilterResourceRequirements:
        break;
    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}

static
BOOLEAN
DiskHandlePnpRequest(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    PUCHAR base;
    ULONG offset;
    PSRBEX_DATA exData;
    PSRBEX_DATA_PNP pnp;
    PDEVICE_CONTEXT extension;
    UCHAR targetId;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;

    if (Srb->NumSrbExData != 1 || Srb->SrbExDataOffset == NULL) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    base = (PUCHAR)Srb;
    offset = Srb->SrbExDataOffset[0];
    if (offset == 0 || offset >= Srb->SrbLength) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    exData = (PSRBEX_DATA)(base + offset);
    if (exData->Type != SrbExDataTypePnP) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    pnp = (PSRBEX_DATA_PNP)exData;
    if ((pnp->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) != 0) {
        return DiskHandleAdapterPnpRequest(DeviceExtension, Srb, pnp);
    }

    /* adapter 级 PnP 已在上面按 flag 分流；走到这里的 unit 级 PnP 必须带
       BTL8 target 地址。无地址不再隐含 target 0，按非法请求拒绝。 */
    if (!DiskExtractTargetId(Srb, &targetId) ||
        !DiskIsUsableTargetId(targetId)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    switch (pnp->PnPAction) {
    case StorQueryCapabilities:
        DiskFillQueryCapabilities(
            (PDEVICE_CONTEXT)DeviceExtension,
            Srb->DataBuffer,
            Srb->DataTransferLength,
            &Srb->SrbStatus);
        break;
    case StorRemoveDevice:
    case StorSurpriseRemoval:
    case StorStopDevice:
    {
        /* 系统把该 unit 移除了（任务栏“安全删除硬件”/PnP remove）：在同一个
           结算入口里完成在途 I/O，并交付/暂存 TargetRemoved 事件，让应用把
           盘转回未挂载。与 CreateDisk 复用 target 用 LifecycleBusy 互斥；
           拿不到栅栏说明建盘正在进行，这次通知属于旧实例，直接跳过。 */
        PYUME_DISK disk;
        UINT64 instance;
        YUMEDISK_DISK_EVENT eventRecord;

        disk = &extension->Disk[targetId];
        if (DiskTryAcquireTargetLifecycle(disk)) {
            instance = DiskSnapshotInstance(disk);
            /* SystemConfirmed 为 0 说明新实例还没被系统枚举过：这条系统
               移除只能属于上一个实例，跳过结算和事件，避免清掉新盘的
               在途 I/O。 */
            if (disk->Configured &&
                disk->Present &&
                InterlockedCompareExchange(&disk->SystemConfirmed, 0, 0) != 0 &&
                DiskInstanceIsCurrent(disk, instance)) {
                RtlZeroMemory(&eventRecord, sizeof(eventRecord));
                eventRecord.EventKind = YumeDiskDiskEventTargetRemoved;
                DiskCompleteTargetPendingWithEvent(
                    DeviceExtension,
                    targetId,
                    instance,
                    STATUS_DEVICE_DOES_NOT_EXIST,
                    &eventRecord);
            }
            DiskReleaseTargetLifecycle(disk);
        }
        break;
    }
    case StorStartDevice:
        /* 系统已经为这个实例创建/启动 unit：从这里起，移除通知可能是
           新盘的，不再按“旧实例”丢弃。 */
        if (targetId < extension->MaxTargets) {
            InterlockedExchange(
                &extension->Disk[targetId].SystemConfirmed,
                1);
        }
        break;
    case StorQueryResourceRequirements:
    case StorFilterResourceRequirements:
        break;
    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}

static
SCSI_UNIT_CONTROL_STATUS
DiskUnitControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_UNIT_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters
)
{
    PDEVICE_CONTEXT extension;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    switch (ControlType) {
    case ScsiQuerySupportedUnitControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list;

        list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (ScsiQuerySupportedUnitControlTypes < list->MaxControlType) {
            list->SupportedTypeList[ScsiQuerySupportedUnitControlTypes] = TRUE;
        }
        if (ScsiUnitQueryBusType < list->MaxControlType) {
            list->SupportedTypeList[ScsiUnitQueryBusType] = TRUE;
        }
        if (ScsiUnitRemove < list->MaxControlType) {
            list->SupportedTypeList[ScsiUnitRemove] = TRUE;
        }
        if (ScsiUnitSurpriseRemoval < list->MaxControlType) {
            list->SupportedTypeList[ScsiUnitSurpriseRemoval] = TRUE;
        }
        return ScsiUnitControlSuccess;
    }
    case ScsiUnitRemove:
    case ScsiUnitSurpriseRemoval:
    {
        /* 系统把该 LUN 从总线上移除（任务栏“安全删除硬件”、设备管理器
           卸载等）时 StorPort 走 HwUnitControl 通知，不走 PnP SRB。和 PnP
           移除一样走唯一的结算入口，并受 LifecycleBusy 保护：建盘正在进行
           时这次通知属于旧实例，跳过结算但仍向 StorPort 报成功。 */
        PSTOR_ADDRESS address;
        PSTOR_ADDR_BTL8 btl8;
        PYUME_DISK disk;
        UINT64 instance;
        YUMEDISK_DISK_EVENT eventRecord;

        address = (PSTOR_ADDRESS)Parameters;
        if (address == NULL ||
            address->Type != STOR_ADDRESS_TYPE_BTL8 ||
            address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) {
            return ScsiUnitControlUnsuccessful;
        }

        btl8 = (PSTOR_ADDR_BTL8)address;
        if (btl8->Path != 0 ||
            btl8->Lun != 0 ||
            btl8->Target >= extension->MaxTargets ||
            !DiskIsUsableTargetId(btl8->Target)) {
            return ScsiUnitControlUnsuccessful;
        }

        disk = &extension->Disk[btl8->Target];
        if (DiskTryAcquireTargetLifecycle(disk)) {
            instance = DiskSnapshotInstance(disk);
            /* SystemConfirmed 为 0 说明新实例还没被系统枚举过：这条系统
               移除只能属于上一个实例，跳过结算和事件，避免清掉新盘的
               在途 I/O。 */
            if (disk->Configured &&
                disk->Present &&
                InterlockedCompareExchange(&disk->SystemConfirmed, 0, 0) != 0 &&
                DiskInstanceIsCurrent(disk, instance)) {
                RtlZeroMemory(&eventRecord, sizeof(eventRecord));
                eventRecord.EventKind = YumeDiskDiskEventTargetRemoved;
                DiskCompleteTargetPendingWithEvent(
                    DeviceExtension,
                    btl8->Target,
                    instance,
                    STATUS_DEVICE_DOES_NOT_EXIST,
                    &eventRecord);
            }
            DiskReleaseTargetLifecycle(disk);
        }
        return ScsiUnitControlSuccess;
    }
    case ScsiUnitQueryBusType:
    {
        PSTOR_UNIT_CONTROL_QUERY_BUS_TYPE query;
        PSTOR_ADDR_BTL8 address;

        query = (PSTOR_UNIT_CONTROL_QUERY_BUS_TYPE)Parameters;
        if (query == NULL || query->Address == NULL) {
            return ScsiUnitControlUnsuccessful;
        }

        if (query->Address->Type != STOR_ADDRESS_TYPE_BTL8 ||
            query->Address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) {
            return ScsiUnitControlUnsuccessful;
        }

        address = (PSTOR_ADDR_BTL8)query->Address;
        if (address->Path != 0 ||
            address->Lun != 0 ||
            address->Target >= extension->MaxTargets ||
            !DiskIsUsableTargetId(address->Target)) {
            return ScsiUnitControlUnsuccessful;
        }

        query->BusType = BusTypeVirtual;
        return ScsiUnitControlSuccess;
    }
    default:
        return ScsiUnitControlNotSupported;
    }
}

static
BOOLEAN
DiskHandleExecuteScsi(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    UCHAR targetId;
    PUCHAR base;
    ULONG offset;
    PSRBEX_DATA exData;
    PSRBEX_DATA_SCSI_CDB16 cdb16;

    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    /* EXECUTE_SCSI 必须带 BTL8 target 地址；无地址不再隐含 target 0，
       按非法请求拒绝。 */
    if (!DiskExtractTargetId(Srb, &targetId)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    if (Srb->NumSrbExData != 1 || Srb->SrbExDataOffset == NULL) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    base = (PUCHAR)Srb;
    offset = Srb->SrbExDataOffset[0];
    if (offset == 0 || offset >= Srb->SrbLength) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    exData = (PSRBEX_DATA)(base + offset);
    if (exData->Type != SrbExDataTypeScsiCdb16) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    cdb16 = (PSRBEX_DATA_SCSI_CDB16)exData;
    cdb16->ScsiStatus = SCSISTAT_GOOD;

    /* Complete the SRB only when the CDB handler did not hand it to the read or
       write queue. Reading SrbStatus back here instead is not equivalent: the
       queue owns the SRB from the moment it enqueues it, so a completion that
       lands while the queue call is still running would leave a status that
       looks final and make this complete the same SRB twice. */
    if (!DiskHandleScsiCdb(
            DeviceExtension,
            Srb,
            targetId,
            &Srb->SrbStatus,
            &cdb16->ScsiStatus,
            (PUCHAR)Srb->DataBuffer,
            &Srb->DataTransferLength,
            (PUCHAR)cdb16->SenseInfoBuffer,
            &cdb16->SenseInfoBufferLength,
            (PCDB)cdb16->Cdb)) {
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
    }

    return TRUE;
}

static
BOOLEAN
DiskStartStorageRequest(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    UCHAR targetId;
    PDEVICE_CONTEXT extension;
    BOOLEAN outstanding;
    BOOLEAN busReset;
    ULONG abortTarget;
    UINT64 abortInstance;
    UINT64 copyWatermark;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    abortInstance = 0ull;
    copyWatermark = 0ull;
    busReset = FALSE;
#ifdef SRB_FUNCTION_RESET_BUS
    busReset = (Srb->SrbFunction == SRB_FUNCTION_RESET_BUS);
#endif

    switch (Srb->SrbFunction) {
#ifdef SRB_FUNCTION_ABORT_COMMAND
    case SRB_FUNCTION_ABORT_COMMAND:
#endif
#ifdef SRB_FUNCTION_RESET_DEVICE
    case SRB_FUNCTION_RESET_DEVICE:
#endif
#ifdef SRB_FUNCTION_RESET_LOGICAL_UNIT
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
#endif
#ifdef SRB_FUNCTION_RESET_BUS
    case SRB_FUNCTION_RESET_BUS:
#endif
        if (busReset) {
            /* RESET_BUS 始终按总线级处理，不依赖 SRB 是否携带 target 地址：
               覆盖全部 target、实例 0、一个全局水位。 */
            abortInstance = 0ull;
            outstanding = DiskAbortAllPending(
                DeviceExtension,
                STATUS_CANCELLED,
                &copyWatermark);
            abortTarget = YUME_FLUSH_ALL_TARGETS;
        } else if (DiskExtractTargetId(Srb, &targetId)) {
            /* 单个 target 的 abort/reset 只结算它当前这个实例；target 在
               复位期间被复用的话，按实例号加写事件水位丢弃新实例的拷贝，
               旧实例的拷贝仍要等完。
               直接媒体请求也在这个入口里暂停、摘除、恢复：没开始的由取消
               路径摘走完成，已 Started 的标 Aborted 并由 worker 在锁页之后
               跳过；取消路径返回前还会等正在拷贝的那一笔退出 CopyLock。
               DIRECT ACK 的锁外拷贝不能从 DISPATCH 等，返回非零时交给
               PASSIVE flush worker 等旧实例的拷贝排空后再完成 reset SRB。 */
            abortInstance = (targetId < extension->MaxTargets)
                ? DiskSnapshotInstance(&extension->Disk[targetId])
                : 0ull;
            outstanding = DiskAbortTargetPending(
                DeviceExtension,
                targetId,
                abortInstance,
                STATUS_CANCELLED,
                &copyWatermark);
            abortTarget = targetId;
        } else {
            /* 无地址 != target 0，也不等于总线 reset：总线复位有独立的
               SRB_FUNCTION_RESET_BUS 入口。abort/reset 的 target 地址缺失或
               非法时没有可断言的 target 归属，按非法请求完成，不能扩展成
               取消所有 target 的排队写。 */
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
            StorPortNotification(RequestComplete, DeviceExtension, Srb);
            return TRUE;
        }

        if (outstanding) {
            /* HwStartIo 在 DISPATCH 不能阻塞：SRB 保持 pending，由 flush
               worker 在 PASSIVE 等旧实例的 DIRECT ACK 拷贝结束（整次等待
               共享一个 5 秒 deadline）后完成。等不到就按失败完成，绝不把
               “旧写还能改介质”的 reset 报成成功。 */
            Srb->SrbStatus = SRB_STATUS_PENDING;
            if (!DiskQueueDirectAckBarrierSrb(
                    DeviceExtension,
                    Srb,
                    abortTarget,
                    abortInstance,
                    copyWatermark)) {
                Srb->SrbStatus = SRB_STATUS_ERROR;
                StorPortNotification(RequestComplete, DeviceExtension, Srb);
            }
            return TRUE;
        }

        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    default:
        break;
    }

    if (Srb->SrbFunction == SRB_FUNCTION_EXECUTE_SCSI) {
        return DiskHandleExecuteScsi(DeviceExtension, Srb);
    }

    if (Srb->SrbFunction == SRB_FUNCTION_IO_CONTROL) {
        return DiskHandleIoControlSrb(DeviceExtension, Srb);
    }

    if (Srb->SrbFunction == SRB_FUNCTION_PNP) {
        return DiskHandlePnpRequest(DeviceExtension, Srb);
    }

    if (Srb->SrbFunction == SRB_FUNCTION_FLUSH) {
        /* 入队前先写 pending：flush worker 可能在这笔调用返回之前就完成
           SRB，调用方不能在返回后再改它的字段。返回值表达所有权，失败时
           worker 没有碰过这笔 SRB，由这里写最终状态。 */
        Srb->SrbStatus = SRB_STATUS_PENDING;
        if (DiskQueueFlushSrb(DeviceExtension, Srb, YUME_FLUSH_ALL_TARGETS)) {
            return TRUE;
        }
        Srb->SrbStatus = SRB_STATUS_ERROR;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}

static
ULONG
DiskFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PVOID LowerDevice,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Again
)
{
    BOOLEAN featureList[StorportFeatureMax];

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Again);

    RtlZeroMemory(featureList, sizeof(featureList));
    featureList[StorportFeatureBusTypeUnitControl] = TRUE;
    (VOID)StorPortSetFeatureList(DeviceExtension, StorportFeatureMax, featureList);
    (VOID)StorPortSetAdapterBusType(DeviceExtension, BusTypeVirtual);

    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->MaximumNumberOfTargets = YUMEDISK_MAX_TARGETS;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->TaggedQueuing = TRUE;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    ConfigInfo->AlignmentMask = FILE_QUAD_ALIGNMENT;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;

    /* Storport leaves NumberOfPhysicalBreaks at its 0x11 default, so the
       storage stack reports MaximumPhysicalPages=17 and NTFS splits every
       1 MiB request into sixteen 64 KiB SRBs. Each SRB costs one slot fill
       and one ack, so a split 1 MiB read pays sixteen of them. Declare the
       real 1 MiB transfer capability so one upper layer request arrives as
       one SRB. */
    ConfigInfo->MaximumTransferLength = YUMEDISK_SCSI_MAX_TRANSFER_BYTES;
    ConfigInfo->NumberOfPhysicalBreaks = YUMEDISK_SCSI_MAX_TRANSFER_PAGES;
    return SP_RETURN_FOUND;
}

static
BOOLEAN
DiskInitializeAdapter(
    _In_ PVOID DeviceExtension
)
{
    PDEVICE_CONTEXT extension;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    RtlZeroMemory(extension, sizeof(*extension));
    extension->MaxTargets = YUMEDISK_MAX_TARGETS;

    /* 实验开关：HwFindAdapter 里读到后会被这里清零，所以放在这里读。 */
    DiskInitializeFlushWorker(extension);

    KeInitializeSpinLock(&extension->SessionLock);
    KeInitializeSpinLock(&extension->ControlEndpointLock);

    for (index = 0; index < extension->MaxTargets; ++index) {
        KeInitializeSpinLock(&extension->Disk[index].BufferLock);
        KeInitializeSpinLock(&extension->Disk[index].InstanceLock);
        KeInitializeSpinLock(&extension->Disk[index].Queue.ReadQueueLock);
        KeInitializeSpinLock(&extension->Disk[index].Queue.WriteQueueLock);
        KeInitializeSpinLock(&extension->Disk[index].EventSlot.Lock);
        ExInitializeRundownProtection(&extension->Disk[index].MediaRundown);
        extension->Disk[index].SectorSize = YUMEDISK_DEFAULT_SECTOR_SIZE;
    }

    /* 每盘直写队列在这里初始化，线程等到 CreateDisk 给了 section 视图再建。 */
    DiskInitializeMediaWorker(extension);

    /* 队列重置会取 per-target 锁，所以放在锁初始化之后。 */
    DiskInitializeQueueState(extension);

    return TRUE;
}

static
BOOLEAN
DiskStartIo(
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
)
{
    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification(RequestComplete, DeviceExtension, Srb);
        return TRUE;
    }

    return DiskStartStorageRequest(DeviceExtension, (PSTORAGE_REQUEST_BLOCK)Srb);
}

static
BOOLEAN
DiskResetBus(
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId
)
{
    PDEVICE_CONTEXT extension;
    BOOLEAN outstanding;
    UINT64 copyWatermark;

    extension = (PDEVICE_CONTEXT)DeviceExtension;

    /* 总线复位覆盖所有 target：先暂停各盘直写、摘除还没开始的直接媒体
       请求，再完成批量队列，最后恢复（弹出的暂停状态保持不变）。水位
       覆盖所有 target 在复位之前接受的写，之后到达的写不拖住等待。 */
    outstanding = DiskAbortAllPending(
        extension,
        STATUS_CANCELLED,
        &copyWatermark);
    if (outstanding) {
        /* DIRECT ACK 的锁外拷贝在提交者进程上下文的 PASSIVE 上运行；回到
           PASSIVE 才能等它。整次等待共享一个 5 秒 deadline；若这个回调实际
           运行在 DISPATCH（或有拷贝超时），返回 FALSE 表示复位没有完成——
           不能把可能还在写介质的复位报成功。 */
        if (KeGetCurrentIrql() >= DISPATCH_LEVEL ||
            !DiskWaitDirectAckCopiesIdle(
                extension,
                YUME_FLUSH_ALL_TARGETS,
                0ull,
                copyWatermark,
                YUME_DIRECT_ACK_COPY_TIMEOUT_MS)) {
            UNREFERENCED_PARAMETER(PathId);
            return FALSE;
        }
    }
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;
}

SCSI_ADAPTER_CONTROL_STATUS
DiskAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters
)
{
    UNREFERENCED_PARAMETER(DeviceExtension);

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list;

        list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (ScsiQuerySupportedControlTypes < list->MaxControlType) {
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }
        if (ScsiStopAdapter < list->MaxControlType) {
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (ScsiRestartAdapter < list->MaxControlType) {
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        if (ScsiAdapterPrepareForBusReScan < list->MaxControlType) {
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

NTSTATUS
DiskDriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    NTSTATUS status;
    HW_INITIALIZATION_DATA hwInitData;

    RtlZeroMemory(&hwInitData, sizeof(hwInitData));
    hwInitData.HwInitializationDataSize = sizeof(hwInitData);
    hwInitData.HwFindAdapter = (PVOID)DiskFindAdapter;
    hwInitData.HwInitialize = DiskInitializeAdapter;
    hwInitData.HwStartIo = DiskStartIo;
    hwInitData.HwAdapterControl = DiskAdapterControl;
    hwInitData.HwUnitControl = DiskUnitControl;
    hwInitData.HwFreeAdapterResources = DiskFreeAdapterResources;
    hwInitData.HwResetBus = DiskResetBus;
    hwInitData.AdapterInterfaceType = Internal;
    /* The virtual LUN has no transport head limit, so advertise tagged
       queuing together with the per-LUN depth set on INQUIRY. */
    hwInitData.TaggedQueuing = TRUE;
    hwInitData.MultipleRequestPerLu = TRUE;
    hwInitData.AutoRequestSense = TRUE;
    hwInitData.DeviceExtensionSize = sizeof(DEVICE_CONTEXT);
    hwInitData.SpecificLuExtensionSize = 0;
    hwInitData.FeatureSupport =
        STOR_FEATURE_VIRTUAL_MINIPORT |
        STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES;

    status = StorPortInitialize(
        DriverObject,
        RegistryPath,
        (PHW_INITIALIZATION_DATA)&hwInitData,
        NULL);

    return status;
}

