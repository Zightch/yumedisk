#include "MemDiskSCSI.h"

#pragma warning(disable: 4100)
#pragma warning(disable: 4189)

static UINT32
ReadBe32(_In_reads_(4) const UCHAR* Bytes)
{
    return ((UINT32)Bytes[0] << 24) | ((UINT32)Bytes[1] << 16) |
        ((UINT32)Bytes[2] << 8) | Bytes[3];
}

static UINT64
ReadBe64(_In_reads_(8) const UCHAR* Bytes)
{
    return ((UINT64)Bytes[0] << 56) | ((UINT64)Bytes[1] << 48) |
        ((UINT64)Bytes[2] << 40) | ((UINT64)Bytes[3] << 32) |
        ((UINT64)Bytes[4] << 24) | ((UINT64)Bytes[5] << 16) |
        ((UINT64)Bytes[6] << 8) | Bytes[7];
}

static BOOLEAN
ExtractTargetId(_In_ PSTORAGE_REQUEST_BLOCK Srb, _Out_ UCHAR* TargetId)
{
    PUCHAR base;
    PSTOR_ADDRESS address;
    PSTOR_ADDR_BTL8 btl8;

    *TargetId = 0;
    if (Srb->AddressOffset == 0) {
        return TRUE;
    }
    if (Srb->AddressOffset >= Srb->SrbLength) {
        return FALSE;
    }
    base = (PUCHAR)Srb;
    address = (PSTOR_ADDRESS)(base + Srb->AddressOffset);
    if (address->Type != STOR_ADDRESS_TYPE_BTL8 ||
        address->AddressLength != STOR_ADDR_BTL8_ADDRESS_LENGTH) {
        return FALSE;
    }
    btl8 = (PSTOR_ADDR_BTL8)address;
    if (btl8->Path != 0 || btl8->Lun != 0 || btl8->Target >= MEMDISK_MAX_TARGETS) {
        return FALSE;
    }
    *TargetId = btl8->Target;
    return TRUE;
}

static VOID
CompleteSrb(_In_ PVOID DeviceExtension, _In_ PSTORAGE_REQUEST_BLOCK Srb, _In_ UCHAR Status)
{
    Srb->SrbStatus = Status;
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
}

static VOID
FillSense(_Out_writes_bytes_opt_(*Length) PUCHAR Buffer, _Inout_ UCHAR* Length, _In_ UCHAR SenseKey, _In_ UCHAR Asc)
{
    UCHAR count;
    if (Buffer == NULL || Length == NULL || *Length == 0) {
        return;
    }
    count = min(*Length, 18u);
    RtlZeroMemory(Buffer, count);
    Buffer[0] = 0x70;
    if (count > 2) Buffer[2] = SenseKey;
    if (count > 7) Buffer[7] = (UCHAR)(count - 8);
    if (count > 12) Buffer[12] = Asc;
    *Length = count;
}

static BOOLEAN
ParseRwCdb(
    _In_ PCDB Cdb,
    _In_ ULONG SectorSize,
    _In_ ULONG TransferLength,
    _Out_ UINT64* Lba,
    _Out_ ULONG* Blocks
)
{
    const UCHAR* b = Cdb->AsByte;
    ULONG blocks;
    UINT64 lba;
    switch (b[0]) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        lba = ((UINT32)(b[1] & 0x1f) << 16) | ((UINT32)b[2] << 8) | b[3];
        blocks = b[4] == 0 ? 256u : b[4];
        break;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        lba = ReadBe32(&b[2]);
        blocks = ((ULONG)b[7] << 8) | b[8];
        break;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
        lba = ReadBe32(&b[2]);
        blocks = ReadBe32(&b[6]);
        break;
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        lba = ReadBe64(&b[2]);
        blocks = ReadBe32(&b[10]);
        break;
    default:
        return FALSE;
    }
    if ((UINT64)blocks * SectorSize != TransferLength) {
        return FALSE;
    }
    *Lba = lba;
    *Blocks = blocks;
    return TRUE;
}

static VOID
HandleInquiry(_Inout_ PUCHAR Buffer, _In_ ULONG Length, _In_ PCDB Cdb, _Out_ ULONG* Actual, _Out_ UCHAR* Status)
{
    if (Cdb->CDB6INQUIRY3.EnableVitalProductData) {
        if (Cdb->CDB6INQUIRY3.PageCode == VPD_SUPPORTED_PAGES) {
            if (Length < 6) { *Status = SRB_STATUS_DATA_OVERRUN; return; }
            RtlZeroMemory(Buffer, min(Length, 6u));
            Buffer[0] = DIRECT_ACCESS_DEVICE;
            Buffer[1] = VPD_SUPPORTED_PAGES;
            Buffer[3] = 2;
            Buffer[4] = VPD_SUPPORTED_PAGES;
            Buffer[5] = VPD_BLOCK_DEVICE_CHARACTERISTICS;
            *Actual = 6;
            return;
        }
        if (Cdb->CDB6INQUIRY3.PageCode == VPD_BLOCK_DEVICE_CHARACTERISTICS) {
            if (Length < 8) { *Status = SRB_STATUS_DATA_OVERRUN; return; }
            RtlZeroMemory(Buffer, min(Length, 64u));
            Buffer[0] = DIRECT_ACCESS_DEVICE;
            Buffer[1] = VPD_BLOCK_DEVICE_CHARACTERISTICS;
            Buffer[3] = 0x3c;
            Buffer[4] = 0;
            Buffer[5] = 1;
            *Actual = min(Length, 64u);
            return;
        }
        *Status = SRB_STATUS_INVALID_REQUEST;
        return;
    }

    if (Length < INQUIRYDATABUFFERSIZE) {
        *Status = SRB_STATUS_DATA_OVERRUN;
        return;
    }
    {
        PINQUIRYDATA inquiry = (PINQUIRYDATA)Buffer;
        RtlZeroMemory(inquiry, INQUIRYDATABUFFERSIZE);
        inquiry->DeviceType = DIRECT_ACCESS_DEVICE;
        inquiry->DeviceTypeQualifier = DEVICE_QUALIFIER_ACTIVE;
        inquiry->RemovableMedia = FALSE;
        inquiry->CommandQueue = TRUE;
        inquiry->Versions = 0x05;
        RtlCopyMemory(inquiry->VendorId, "Zightch", 8);
        RtlCopyMemory(inquiry->ProductId, "MemDiskSCSI     ", 16);
        RtlCopyMemory(inquiry->ProductRevisionLevel, "1.0 ", 4);
    }
    *Actual = INQUIRYDATABUFFERSIZE;
}

static VOID
HandleScsi(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ PCDB Cdb,
    _Out_ UCHAR* ScsiStatus,
    _In_ PUCHAR SenseBuffer,
    _Inout_ UCHAR* SenseLength)
{
    PMEMDISK_DEVICE_CONTEXT ctx = (PMEMDISK_DEVICE_CONTEXT)DeviceExtension;
    PUCHAR data = (PUCHAR)Srb->DataBuffer;
    ULONG transfer = Srb->DataTransferLength;
    ULONG actual = 0;
    UINT64 lba;
    ULONG blocks;
    UCHAR status = SRB_STATUS_SUCCESS;
    UCHAR scsiStatus = SCSISTAT_GOOD;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    switch (Cdb->CDB6GENERIC.OperationCode) {
    case SCSIOP_INQUIRY:
        HandleInquiry(data, transfer, Cdb, &actual, &status);
        break;
    case SCSIOP_REPORT_LUNS:
        if (transfer < 16) { status = SRB_STATUS_DATA_OVERRUN; break; }
        RtlZeroMemory(data, 16);
        data[3] = 8;
        actual = 16;
        break;
    case SCSIOP_READ_CAPACITY:
        if (transfer < sizeof(READ_CAPACITY_DATA)) { status = SRB_STATUS_DATA_OVERRUN; break; }
        {
            UINT32 maxLba = (ctx->SectorCount - 1 > MAXULONG) ? MAXULONG : (UINT32)(ctx->SectorCount - 1);
            UINT32 sector = ctx->SectorSize;
            REVERSE_BYTES_4(data, &maxLba);
            REVERSE_BYTES_4(data + 4, &sector);
        }
        actual = sizeof(READ_CAPACITY_DATA);
        break;
    case SCSIOP_READ_CAPACITY16:
        if (transfer < sizeof(READ_CAPACITY_DATA_EX) || Cdb->READ_CAPACITY16.ServiceAction != SERVICE_ACTION_READ_CAPACITY16) {
            status = SRB_STATUS_INVALID_REQUEST;
            break;
        }
        RtlZeroMemory(data, min(transfer, (ULONG)sizeof(READ_CAPACITY16_DATA)));
        {
            UINT64 maxLba = ctx->SectorCount - 1;
            UINT32 sector = ctx->SectorSize;
            REVERSE_BYTES_8(data, &maxLba);
            REVERSE_BYTES_4(data + 8, &sector);
        }
        actual = min(transfer, (ULONG)sizeof(READ_CAPACITY16_DATA));
        break;
    case SCSIOP_REQUEST_SENSE:
        {
            UCHAR localSenseLength = (UCHAR)min(transfer, 18u);
            FillSense(data, &localSenseLength, 0, 0);
            actual = localSenseLength;
        }
        break;
    case SCSIOP_MODE_SENSE:
        if (transfer < 4) { status = SRB_STATUS_DATA_OVERRUN; break; }
        RtlZeroMemory(data, 4); data[0] = 3; data[2] = 0; actual = 4;
        break;
    case SCSIOP_MODE_SENSE10:
        if (transfer < 8) { status = SRB_STATUS_DATA_OVERRUN; break; }
        RtlZeroMemory(data, 8); data[1] = 6; data[2] = 0; actual = 8;
        break;
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY16:
    case SCSIOP_MEDIUM_REMOVAL:
        actual = 0;
        break;
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        if (data == NULL || !ParseRwCdb(Cdb, ctx->SectorSize, transfer, &lba, &blocks) ||
            lba >= ctx->SectorCount || blocks > ctx->SectorCount - lba) {
            status = SRB_STATUS_INVALID_REQUEST;
            scsiStatus = SCSISTAT_CHECK_CONDITION;
            FillSense(SenseBuffer, SenseLength, SCSI_SENSE_ILLEGAL_REQUEST, 0x21);
            break;
        }
        if (Cdb->CDB6GENERIC.OperationCode == SCSIOP_READ6 ||
            Cdb->CDB6GENERIC.OperationCode == SCSIOP_READ ||
            Cdb->CDB6GENERIC.OperationCode == SCSIOP_READ12 ||
            Cdb->CDB6GENERIC.OperationCode == SCSIOP_READ16) {
            RtlCopyMemory(data, ctx->Buffer + ((SIZE_T)lba * ctx->SectorSize), transfer);
        } else {
            RtlCopyMemory(ctx->Buffer + ((SIZE_T)lba * ctx->SectorSize), data, transfer);
        }
        actual = transfer;
        break;
    default:
        status = SRB_STATUS_INVALID_REQUEST;
        break;
    }
    Srb->SrbStatus = status;
    *ScsiStatus = scsiStatus;
    Srb->DataTransferLength = actual;
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
}

static BOOLEAN
HandleExecuteScsi(_In_ PVOID DeviceExtension, _In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PUCHAR base;
    PSRBEX_DATA exData;
    PSRBEX_DATA_SCSI_CDB16 cdb16;
    UCHAR targetId;

    if (!ExtractTargetId(Srb, &targetId) || targetId != 0 || Srb->NumSrbExData != 1 || Srb->SrbExDataOffset == NULL) {
        CompleteSrb(DeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }
    base = (PUCHAR)Srb;
    if (Srb->SrbExDataOffset[0] == 0 || Srb->SrbExDataOffset[0] >= Srb->SrbLength) {
        CompleteSrb(DeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }
    exData = (PSRBEX_DATA)(base + Srb->SrbExDataOffset[0]);
    if (exData->Type != SrbExDataTypeScsiCdb16) {
        CompleteSrb(DeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }
    cdb16 = (PSRBEX_DATA_SCSI_CDB16)exData;
    cdb16->ScsiStatus = SCSISTAT_GOOD;
    HandleScsi(
        DeviceExtension,
        Srb,
        (PCDB)cdb16->Cdb,
        &cdb16->ScsiStatus,
        (PUCHAR)cdb16->SenseInfoBuffer,
        &cdb16->SenseInfoBufferLength);
    return TRUE;
}

static BOOLEAN
HandlePnp(_In_ PVOID DeviceExtension, _In_ PSTORAGE_REQUEST_BLOCK Srb)
{
    PSCSI_PNP_REQUEST_BLOCK pnp = (PSCSI_PNP_REQUEST_BLOCK)Srb;
    pnp->SrbStatus = SRB_STATUS_SUCCESS;
    if ((pnp->SrbPnPFlags & SRB_PNP_FLAGS_ADAPTER_REQUEST) == 0 &&
        (pnp->PathId != 0 || pnp->Lun != 0 || pnp->TargetId != 0)) {
        pnp->SrbStatus = SRB_STATUS_INVALID_REQUEST;
    } else if (pnp->PnPAction == StorQueryCapabilities && pnp->DataBuffer != NULL &&
        pnp->DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES)) {
        if (pnp->DataTransferLength >= sizeof(STOR_DEVICE_CAPABILITIES_EX)) {
            PSTOR_DEVICE_CAPABILITIES_EX ex = (PSTOR_DEVICE_CAPABILITIES_EX)pnp->DataBuffer;
            RtlZeroMemory(ex, sizeof(*ex));
            ex->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
            ex->Size = sizeof(*ex);
            ex->SilentInstall = 1;
            ex->RawDeviceOK = 1;
        } else {
            PSTOR_DEVICE_CAPABILITIES caps = (PSTOR_DEVICE_CAPABILITIES)pnp->DataBuffer;
            RtlZeroMemory(caps, sizeof(*caps));
            caps->Version = STOR_DEVICE_CAPABILITIES_EX_VERSION_1;
            caps->SilentInstall = 1;
        }
    }
    StorPortNotification(RequestComplete, DeviceExtension, Srb);
    return TRUE;
}

static BOOLEAN
FindAdapter(_In_ PVOID DeviceExtension, _In_ PVOID HwContext, _In_ PVOID BusInformation,
    _In_ PVOID LowerDevice, _In_ PCHAR ArgumentString, _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Again)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(LowerDevice);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Again);
    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->MaximumNumberOfTargets = MEMDISK_MAX_TARGETS;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->SrbType = SRB_TYPE_STORAGE_REQUEST_BLOCK;
    ConfigInfo->AlignmentMask = FILE_QUAD_ALIGNMENT;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    (VOID)StorPortSetAdapterBusType(DeviceExtension, BusTypeVirtual);
    return SP_RETURN_FOUND;
}

static BOOLEAN
InitializeAdapter(_In_ PVOID DeviceExtension)
{
    PMEMDISK_DEVICE_CONTEXT ctx = (PMEMDISK_DEVICE_CONTEXT)DeviceExtension;
    ctx->Size = MEMDISK_SIZE_BYTES;
    ctx->SectorSize = MEMDISK_SECTOR_SIZE;
    ctx->SectorCount = ctx->Size / ctx->SectorSize;
    ctx->Buffer = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)ctx->Size, MEMDISK_TAG);
    return ctx->Buffer != NULL;
}

static VOID
FreeAdapterResources(_In_ PVOID DeviceExtension)
{
    PMEMDISK_DEVICE_CONTEXT ctx = (PMEMDISK_DEVICE_CONTEXT)DeviceExtension;
    if (ctx->Buffer != NULL) {
        ExFreePoolWithTag(ctx->Buffer, MEMDISK_TAG);
        ctx->Buffer = NULL;
    }
}

static BOOLEAN
StartIo(_In_ PVOID DeviceExtension, _In_ PSCSI_REQUEST_BLOCK Srb)
{
    PSTORAGE_REQUEST_BLOCK storage = (PSTORAGE_REQUEST_BLOCK)Srb;
    if (Srb->Function != SRB_FUNCTION_STORAGE_REQUEST_BLOCK) {
        CompleteSrb(DeviceExtension, storage, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }
    if (storage->SrbFunction == SRB_FUNCTION_EXECUTE_SCSI) {
        return HandleExecuteScsi(DeviceExtension, storage);
    }
    if (storage->SrbFunction == SRB_FUNCTION_PNP) {
        return HandlePnp(DeviceExtension, storage);
    }
    CompleteSrb(DeviceExtension, storage, SRB_STATUS_INVALID_REQUEST);
    return TRUE;
}

static BOOLEAN
ResetBus(_In_ PVOID DeviceExtension, _In_ ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS
AdapterControl(_In_ PVOID DeviceExtension, _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType, _In_ PVOID Parameters)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(Parameters);
    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
    {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (ScsiQuerySupportedControlTypes < list->MaxControlType) list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (ScsiStopAdapter < list->MaxControlType) list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (ScsiRestartAdapter < list->MaxControlType) list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:
    case ScsiRestartAdapter:
        return ScsiAdapterControlSuccess;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

NTSTATUS
MemDiskDriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    HW_INITIALIZATION_DATA hw;
    RtlZeroMemory(&hw, sizeof(hw));
    hw.HwInitializationDataSize = sizeof(hw);
    hw.HwFindAdapter = (PVOID)FindAdapter;
    hw.HwInitialize = InitializeAdapter;
    hw.HwStartIo = StartIo;
    hw.HwAdapterControl = AdapterControl;
    hw.HwFreeAdapterResources = FreeAdapterResources;
    hw.HwResetBus = ResetBus;
    hw.AdapterInterfaceType = Internal;
    hw.MultipleRequestPerLu = TRUE;
    hw.AutoRequestSense = TRUE;
    hw.DeviceExtensionSize = sizeof(MEMDISK_DEVICE_CONTEXT);
    hw.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT | STOR_FEATURE_FULL_PNP_DEVICE_CAPABILITIES;
    return StorPortInitialize(DriverObject, RegistryPath, &hw, NULL);
}
