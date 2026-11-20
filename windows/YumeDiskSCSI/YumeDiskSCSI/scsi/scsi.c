#include "scsi.h"

#include <ntddscsi.h>

#include "..\media\media.h"
#include "..\queue\event\event.h"
#include "..\queue\lifecycle\lifecycle.h"

static
UINT32
DiskReadBigEndian32(
    _In_reads_(4) const UCHAR* Bytes
)
{
    return ((UINT32)Bytes[0] << 24) |
        ((UINT32)Bytes[1] << 16) |
        ((UINT32)Bytes[2] << 8) |
        Bytes[3];
}

static
UINT64
DiskReadBigEndian64(
    _In_reads_(8) const UCHAR* Bytes
)
{
    return ((UINT64)Bytes[0] << 56) |
        ((UINT64)Bytes[1] << 48) |
        ((UINT64)Bytes[2] << 40) |
        ((UINT64)Bytes[3] << 32) |
        ((UINT64)Bytes[4] << 24) |
        ((UINT64)Bytes[5] << 16) |
        ((UINT64)Bytes[6] << 8) |
        Bytes[7];
}

static
BOOLEAN
DiskTryParseReadWriteCdb(
    _In_ const YUME_DISK* Disk,
    _In_ PCDB Cdb,
    _In_ ULONG TransferLength,
    _Out_ UINT64* Lba,
    _Out_ ULONG* BlockCount
)
{
    const UCHAR* bytes;
    UCHAR opcode;
    UINT64 localLba;
    ULONG localBlockCount;
    ULONGLONG expectedLength;

    bytes = Cdb->AsByte;
    opcode = bytes[0];
    localLba = 0;
    localBlockCount = 0;

    switch (opcode) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        localLba = ((UINT32)(bytes[1] & 0x1f) << 16) |
            ((UINT32)bytes[2] << 8) |
            bytes[3];
        localBlockCount = (bytes[4] == 0) ? 256u : bytes[4];
        break;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        localLba = DiskReadBigEndian32(&bytes[2]);
        localBlockCount = ((UINT32)bytes[7] << 8) | bytes[8];
        break;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
        localLba = DiskReadBigEndian32(&bytes[2]);
        localBlockCount = DiskReadBigEndian32(&bytes[6]);
        break;
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        localLba = DiskReadBigEndian64(&bytes[2]);
        localBlockCount = DiskReadBigEndian32(&bytes[10]);
        break;
    default:
        return FALSE;
    }

    expectedLength = (ULONGLONG)localBlockCount * Disk->SectorSize;
    if (expectedLength != TransferLength) {
        return FALSE;
    }

    *Lba = localLba;
    *BlockCount = localBlockCount;
    return TRUE;
}

static
UCHAR
DiskMapQueueFailureToSrbStatus(
    _In_ NTSTATUS Status
)
{
    switch (Status) {
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_NOT_FOUND:
        return SRB_STATUS_NO_DEVICE;
    case STATUS_BUFFER_TOO_SMALL:
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_DEVICE_REQUEST:
        return SRB_STATUS_INVALID_REQUEST;
    default:
        return SRB_STATUS_ERROR;
    }
}

static
VOID
DiskFillWriteProtectedSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
)
{
    UCHAR senseLength;

    if (SenseInfoBuffer == NULL || SenseInfoBufferLength == NULL || *SenseInfoBufferLength == 0) {
        return;
    }

    senseLength = min(*SenseInfoBufferLength, 18u);
    RtlZeroMemory(SenseInfoBuffer, senseLength);
    SenseInfoBuffer[0] = 0x70;
    if (senseLength > 2) {
        SenseInfoBuffer[2] = SCSI_SENSE_DATA_PROTECT;
    }
    if (senseLength > 7) {
        SenseInfoBuffer[7] = (UCHAR)(senseLength - 8);
    }
    if (senseLength > 12) {
        SenseInfoBuffer[12] = 0x27;
    }
    if (senseLength > 13) {
        SenseInfoBuffer[13] = 0x00;
    }

    *SenseInfoBufferLength = senseLength;
}

static
VOID
DiskFillIllegalRequestSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
)
{
    UCHAR senseLength;

    if (SenseInfoBuffer == NULL || SenseInfoBufferLength == NULL || *SenseInfoBufferLength == 0) {
        return;
    }

    senseLength = min(*SenseInfoBufferLength, 18u);
    RtlZeroMemory(SenseInfoBuffer, senseLength);
    SenseInfoBuffer[0] = 0x70;
    if (senseLength > 2) {
        SenseInfoBuffer[2] = SCSI_SENSE_ILLEGAL_REQUEST;
    }
    if (senseLength > 7) {
        SenseInfoBuffer[7] = (UCHAR)(senseLength - 8);
    }
    if (senseLength > 12) {
        SenseInfoBuffer[12] = 0x26;
    }

    *SenseInfoBufferLength = senseLength;
}

/* 弹出等待期间写被拒绝：ABORTED COMMAND 让上层直接向调用者报错，
   而不是按 NO_DEVICE 把设备摘掉后重试。 */
static
VOID
DiskFillAbortedCommandSense(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
)
{
    UCHAR senseLength;

    if (SenseInfoBuffer == NULL || SenseInfoBufferLength == NULL || *SenseInfoBufferLength == 0) {
        return;
    }

    senseLength = min(*SenseInfoBufferLength, 18u);
    RtlZeroMemory(SenseInfoBuffer, senseLength);
    SenseInfoBuffer[0] = 0x70;
    if (senseLength > 2) {
        SenseInfoBuffer[2] = SCSI_SENSE_ABORTED_COMMAND;
    }
    if (senseLength > 7) {
        SenseInfoBuffer[7] = (UCHAR)(senseLength - 8);
    }

    *SenseInfoBufferLength = senseLength;
}

/* MODE SELECT 参数表里是否请求打开写缓存（caching page 的 WCE 位）。
   设备把 WCE 锁死为 0，不接受用户打开。HeaderLength 区分 6 字节与 10 字节
   参数头：MODE SELECT(6) 的块描述符长度在 byte3，MODE SELECT(10) 在 byte6-7。 */
static
BOOLEAN
DiskModeSelectRequestsWriteCache(
    _In_opt_ PUCHAR DataBuffer,
    _In_ ULONG Length,
    _In_ ULONG HeaderLength
)
{
    ULONG blockDescriptorLength;
    ULONG offset;
    ULONG pageLength;
    ULONG pageEnd;

    if (DataBuffer == NULL || Length < HeaderLength || HeaderLength < 4u) {
        return FALSE;
    }

    if (HeaderLength == 8u) {
        blockDescriptorLength = ((ULONG)DataBuffer[6] << 8) | DataBuffer[7];
    } else {
        blockDescriptorLength = DataBuffer[3];
    }

    if (blockDescriptorLength > Length - HeaderLength) {
        return FALSE;
    }

    offset = HeaderLength + blockDescriptorLength;
    while (offset + 2u <= Length) {
        pageLength = DataBuffer[offset + 1u];
        if ((DataBuffer[offset] & 0x3Fu) == 0x08u) {
            pageEnd = min(Length, offset + 2u + pageLength);
            if (offset + 2u < pageEnd) {
                return (DataBuffer[offset + 2u] & 0x04u) != 0u;
            }
            return FALSE;
        }
        if (pageLength == 0u) {
            break;
        }
        offset += 2u + pageLength;
    }

    return FALSE;
}

static
VOID
DiskFillUnitAttentionSenseDataChanged(
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
)
{
    UCHAR senseLength;

    if (SenseInfoBuffer == NULL || SenseInfoBufferLength == NULL || *SenseInfoBufferLength == 0) {
        return;
    }

    senseLength = min(*SenseInfoBufferLength, 18u);
    RtlZeroMemory(SenseInfoBuffer, senseLength);
    SenseInfoBuffer[0] = 0x70;
    if (senseLength > 2) {
        SenseInfoBuffer[2] = SCSI_SENSE_UNIT_ATTENTION;
    }
    if (senseLength > 7) {
        SenseInfoBuffer[7] = (UCHAR)(senseLength - 8);
    }
    if (senseLength > 12) {
        SenseInfoBuffer[12] = 0x28;
    }
    if (senseLength > 13) {
        SenseInfoBuffer[13] = 0x00;
    }

    *SenseInfoBufferLength = senseLength;
}

static
BOOLEAN
DiskTryReturnPendingDataChangedUa(
    _Inout_ PYUME_DISK Disk,
    _In_ UCHAR TargetId,
    _In_ UCHAR Opcode,
    _In_ const char* Path,
    _Inout_ UCHAR* SrbStatus,
    _Inout_ UCHAR* ScsiStatus,
    _Inout_ ULONG* DataTransferLength,
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength
)
{
    UNREFERENCED_PARAMETER(TargetId);
    UNREFERENCED_PARAMETER(Opcode);
    UNREFERENCED_PARAMETER(Path);

    if (!DiskTryConsumePendingDataChangedUa(Disk)) {
        return FALSE;
    }

    *SrbStatus = SRB_STATUS_ERROR;
    *ScsiStatus = SCSISTAT_CHECK_CONDITION;
    *DataTransferLength = 0;
    DiskFillUnitAttentionSenseDataChanged(SenseInfoBuffer, SenseInfoBufferLength);
    return TRUE;
}

static
VOID
DiskHandleReportLuns(
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    REPORT_LUNS_DATA reportLuns;
    UINT32 lunListSize;
    UINT64 lun0;
    ULONG returnLength;

    RtlZeroMemory(&reportLuns, sizeof(reportLuns));
    lunListSize = sizeof(UINT64);
    lun0 = 0;
    returnLength = min(TransferLength, (ULONG)sizeof(reportLuns));

    REVERSE_BYTES_4(&reportLuns.LunListLength, &lunListSize);
    REVERSE_BYTES_8(&reportLuns.Entry[0], &lun0);
    RtlCopyMemory(DataBuffer, &reportLuns, returnLength);
    *DataTransferLength = returnLength;

    if (TransferLength < sizeof(reportLuns)) {
        *SrbStatus = SRB_STATUS_DATA_OVERRUN;
    }
}

static
VOID
DiskHandleInquiry(
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _In_ PCDB Cdb,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    if (Cdb->CDB6INQUIRY3.EnableVitalProductData != 0) {
        switch (Cdb->CDB6INQUIRY3.PageCode) {
        case VPD_SUPPORTED_PAGES:
        {
            VPD_SUPPORTED_PAGES_PAGE supportedPages;
            ULONG returnLength;

            RtlZeroMemory(&supportedPages, sizeof(supportedPages));
            supportedPages.DeviceType = DIRECT_ACCESS_DEVICE;
            supportedPages.DeviceTypeQualifier = DEVICE_QUALIFIER_ACTIVE;
            supportedPages.PageCode = VPD_SUPPORTED_PAGES;
            supportedPages.PageLength = 2;

            returnLength = min(TransferLength, (ULONG)(sizeof(supportedPages) + supportedPages.PageLength));
            if (returnLength < sizeof(supportedPages)) {
                *SrbStatus = SRB_STATUS_DATA_OVERRUN;
                return;
            }

            RtlCopyMemory(DataBuffer, &supportedPages, sizeof(supportedPages));
            DataBuffer[sizeof(supportedPages) + 0] = VPD_SUPPORTED_PAGES;
            DataBuffer[sizeof(supportedPages) + 1] = VPD_BLOCK_DEVICE_CHARACTERISTICS;
            *DataTransferLength = returnLength;
            return;
        }
        case VPD_BLOCK_DEVICE_CHARACTERISTICS:
        {
            VPD_BLOCK_DEVICE_CHARACTERISTICS_PAGE page;
            ULONG returnLength;

            RtlZeroMemory(&page, sizeof(page));
            page.DeviceType = DIRECT_ACCESS_DEVICE;
            page.DeviceTypeQualifier = DEVICE_QUALIFIER_ACTIVE;
            page.PageCode = VPD_BLOCK_DEVICE_CHARACTERISTICS;
            page.PageLength = 0x3C;
            page.MediumRotationRateMsb = 0x00;
            page.MediumRotationRateLsb = 0x01;

            returnLength = min(TransferLength, (ULONG)sizeof(page));
            if (returnLength < 8u) {
                *SrbStatus = SRB_STATUS_DATA_OVERRUN;
                return;
            }

            RtlCopyMemory(DataBuffer, &page, returnLength);
            *DataTransferLength = returnLength;
            return;
        }
        default:
            *SrbStatus = SRB_STATUS_INVALID_REQUEST;
            return;
        }
    } else {
        PINQUIRYDATA inquiryData;

        if (TransferLength < INQUIRYDATABUFFERSIZE) {
            *SrbStatus = SRB_STATUS_DATA_OVERRUN;
            return;
        }

        inquiryData = (PINQUIRYDATA)DataBuffer;
        RtlZeroMemory(inquiryData, INQUIRYDATABUFFERSIZE);
        inquiryData->DeviceType = DIRECT_ACCESS_DEVICE;
        inquiryData->DeviceTypeQualifier = DEVICE_QUALIFIER_ACTIVE;
        /* 报可移动介质：classpnp 只有在媒体可移动时才会把系统的 eject 请求
           翻译成 START STOP UNIT(LoEj=1)，这是驱动感知“安全删除”的前提。 */
        inquiryData->RemovableMedia = TRUE;
        inquiryData->CommandQueue = TRUE;
        inquiryData->Versions = 0x05;
        inquiryData->VersionDescriptors[0] = 0x0960;
        inquiryData->VersionDescriptors[1] = 0x0060;

        RtlCopyMemory(inquiryData->VendorId, "Zightch", 8);
        RtlCopyMemory(inquiryData->ProductId, "YumeDisk        ", 16);
        RtlCopyMemory(inquiryData->ProductRevisionLevel, "1.0 ", 4);
        *DataTransferLength = INQUIRYDATABUFFERSIZE;
    }
}

static
VOID
DiskHandleReadCapacity10(
    _In_ PYUME_DISK Disk,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    PREAD_CAPACITY_DATA readCapacity;
    UINT64 maxLba64;
    UINT32 maxLba32;
    UINT32 sectorSize32;

    if (TransferLength < sizeof(READ_CAPACITY_DATA)) {
        *SrbStatus = SRB_STATUS_DATA_OVERRUN;
        return;
    }

    readCapacity = (PREAD_CAPACITY_DATA)DataBuffer;
    maxLba64 = Disk->SectorCount - 1;
    maxLba32 = (maxLba64 >= MAXULONG) ? MAXULONG : (UINT32)maxLba64;
    sectorSize32 = Disk->SectorSize;

    REVERSE_BYTES_4(&readCapacity->LogicalBlockAddress, &maxLba32);
    REVERSE_BYTES_4(&readCapacity->BytesPerBlock, &sectorSize32);
    *DataTransferLength = sizeof(READ_CAPACITY_DATA);
}

static
VOID
DiskHandleReadCapacity16(
    _In_ PYUME_DISK Disk,
    _In_ PCDB Cdb,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    PREAD_CAPACITY16_DATA readCapacity16;
    UINT64 maxLba64;
    UINT32 sectorSize32;
    ULONG returnedLength;
    ULONG minimumLength;

    if (Cdb->READ_CAPACITY16.ServiceAction != SERVICE_ACTION_READ_CAPACITY16) {
        *SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return;
    }

    minimumLength = sizeof(READ_CAPACITY_DATA_EX);
    if (TransferLength < minimumLength) {
        *SrbStatus = SRB_STATUS_DATA_OVERRUN;
        return;
    }

    readCapacity16 = (PREAD_CAPACITY16_DATA)DataBuffer;
    returnedLength = minimumLength;
    RtlZeroMemory(readCapacity16, returnedLength);

    maxLba64 = Disk->SectorCount - 1;
    sectorSize32 = Disk->SectorSize;
    REVERSE_BYTES_8(&readCapacity16->LogicalBlockAddress.QuadPart, &maxLba64);
    REVERSE_BYTES_4(&readCapacity16->BytesPerBlock, &sectorSize32);

    if (TransferLength >= (ULONG)FIELD_OFFSET(READ_CAPACITY16_DATA, Reserved3)) {
        returnedLength = (ULONG)FIELD_OFFSET(READ_CAPACITY16_DATA, Reserved3);
        RtlZeroMemory(readCapacity16, returnedLength);
        REVERSE_BYTES_8(&readCapacity16->LogicalBlockAddress.QuadPart, &maxLba64);
        REVERSE_BYTES_4(&readCapacity16->BytesPerBlock, &sectorSize32);
        readCapacity16->ProtectionEnable = 0;
        readCapacity16->ProtectionType = 0;
        readCapacity16->LogicalPerPhysicalExponent = 0;
        readCapacity16->LowestAlignedBlock_MSB = 0;
        readCapacity16->LowestAlignedBlock_LSB = 0;
        readCapacity16->LBPME = 0;
        readCapacity16->LBPRZ = 0;

        if (TransferLength >= sizeof(READ_CAPACITY16_DATA)) {
            returnedLength = sizeof(READ_CAPACITY16_DATA);
            RtlZeroMemory(readCapacity16, returnedLength);
            REVERSE_BYTES_8(&readCapacity16->LogicalBlockAddress.QuadPart, &maxLba64);
            REVERSE_BYTES_4(&readCapacity16->BytesPerBlock, &sectorSize32);
        }
    }

    *DataTransferLength = returnedLength;
}

static
VOID
DiskHandleRequestSense(
    _Inout_ PYUME_DISK Disk,
    _In_ UCHAR TargetId,
    _Inout_updates_bytes_(TransferLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _Out_ ULONG* DataTransferLength
)
{
    ULONG senseLength;

    UNREFERENCED_PARAMETER(TargetId);

    senseLength = min(TransferLength, 18u);
    if (senseLength != 0) {
        RtlZeroMemory(DataBuffer, senseLength);
        if (DiskTryConsumePendingDataChangedUa(Disk)) {
            UCHAR fixedSenseLength;

            fixedSenseLength = (UCHAR)senseLength;
            DiskFillUnitAttentionSenseDataChanged(DataBuffer, &fixedSenseLength);
            senseLength = fixedSenseLength;
        } else {
            DataBuffer[0] = 0x70;
            if (senseLength > 7) {
                DataBuffer[7] = (UCHAR)(senseLength - 8);
            }
        }
    }

    *DataTransferLength = senseLength;
}

#define YUMEDISK_MODE_PAGE_CACHING       0x08
#define YUMEDISK_MODE_PAGE_ALL_PAGES     0x3F
#define YUMEDISK_CACHING_PAGE_BYTES      12
#define YUMEDISK_CACHING_PAGE_LENGTH     0x0A

static
VOID
DiskHandleModeSense(
    _In_ UCHAR PageCode,
    _Inout_updates_bytes_(RequiredLength) PUCHAR DataBuffer,
    _In_ ULONG TransferLength,
    _In_ ULONG HeaderLength,
    _In_ UCHAR DeviceSpecificParameterIndex,
    _In_ BOOLEAN ReadOnly,
    _Out_ ULONG* DataTransferLength,
    _Out_ UCHAR* SrbStatus
)
{
    ULONG required;
    ULONG pageOffset;
    BOOLEAN includeCachingPage;

    includeCachingPage =
        (PageCode == YUMEDISK_MODE_PAGE_CACHING) ||
        (PageCode == YUMEDISK_MODE_PAGE_ALL_PAGES);
    required = HeaderLength +
        (includeCachingPage ? YUMEDISK_CACHING_PAGE_BYTES : 0u);

    if (TransferLength < required) {
        *SrbStatus = SRB_STATUS_DATA_OVERRUN;
        return;
    }

    RtlZeroMemory(DataBuffer, required);

    if (HeaderLength == 4) {
        DataBuffer[0] = (UCHAR)(required - 1);
    } else {
        DataBuffer[0] = 0;
        DataBuffer[1] = (UCHAR)(required - 2);
    }
    if (ReadOnly && DeviceSpecificParameterIndex < required) {
        DataBuffer[DeviceSpecificParameterIndex] = 0x80;
    }

    if (includeCachingPage) {
        /* WCE=0：设备声明没有写缓存，系统不把脏数据留在自己手里；
           classpnp 因此把写缓存标成不可改，策略页的勾选框变灰。
           不置 FUA 支持位。 */
        pageOffset = HeaderLength;
        DataBuffer[pageOffset + 0] = YUMEDISK_MODE_PAGE_CACHING;
        DataBuffer[pageOffset + 1] = YUMEDISK_CACHING_PAGE_LENGTH;
        DataBuffer[pageOffset + 2] = 0x00;
    }

    *DataTransferLength = required;
}

BOOLEAN
DiskHandleScsiCdb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _Inout_ UCHAR* SrbStatus,
    _Inout_ UCHAR* ScsiStatus,
    _Inout_updates_bytes_(*DataTransferLength) PUCHAR DataBuffer,
    _Inout_ ULONG* DataTransferLength,
    _Inout_updates_bytes_opt_(*SenseInfoBufferLength) PUCHAR SenseInfoBuffer,
    _Inout_ UCHAR* SenseInfoBufferLength,
    _In_ PCDB Cdb
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    ULONG transferLength;
    UINT64 lba;
    ULONG blockCount;
    NTSTATUS status;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    transferLength = *DataTransferLength;
    *DataTransferLength = 0;
    *SrbStatus = SRB_STATUS_SUCCESS;
    *ScsiStatus = SCSISTAT_GOOD;

    if (extension == NULL) {
        *SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return FALSE;
    }

    if (!DiskIsTargetVisible(extension, TargetId)) {
        *SrbStatus = SRB_STATUS_INVALID_TARGET_ID;
        return FALSE;
    }

    disk = &extension->Disk[TargetId];

    switch (Cdb->CDB6GENERIC.OperationCode) {
    case SCSIOP_REPORT_LUNS:
        DiskHandleReportLuns(DataBuffer, transferLength, DataTransferLength, SrbStatus);
        break;
    case SCSIOP_INQUIRY:
        /* 系统开始枚举这个实例：此后到达的移除通知才可能属于新盘。 */
        InterlockedExchange(&disk->SystemConfirmed, 1);
        DiskHandleInquiry(DataBuffer, transferLength, Cdb, DataTransferLength, SrbStatus);
        if (*SrbStatus == SRB_STATUS_SUCCESS) {
            /* StorPort only accepts a queue depth once the LUN has answered
               INQUIRY, so the first successful one sets the real depth. */
            (VOID)StorPortSetDeviceQueueDepth(
                DeviceExtension,
                0,
                TargetId,
                0,
                YUMEDISK_MAX_QUEUE_DEPTH);
        }
        DiskRegisterTargetAsyncNotifications(DeviceExtension, TargetId);
        break;
    case SCSIOP_READ_CAPACITY:
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        DiskHandleReadCapacity10(disk, DataBuffer, transferLength, DataTransferLength, SrbStatus);
        break;
    case SCSIOP_READ_CAPACITY16:
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        DiskHandleReadCapacity16(disk, Cdb, DataBuffer, transferLength, DataTransferLength, SrbStatus);
        break;
    case SCSIOP_TEST_UNIT_READY:
        DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength);
        break;
    case SCSIOP_REQUEST_SENSE:
        DiskHandleRequestSense(disk, TargetId, DataBuffer, transferLength, DataTransferLength);
        break;
    case SCSIOP_MODE_SENSE:
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        DiskHandleModeSense(
            Cdb->MODE_SENSE.PageCode,
            DataBuffer,
            transferLength,
            4,
            2,
            disk->ReadOnly,
            DataTransferLength,
            SrbStatus);
        break;
    case SCSIOP_MODE_SENSE10:
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        DiskHandleModeSense(
            Cdb->MODE_SENSE10.PageCode,
            DataBuffer,
            transferLength,
            8,
            3,
            disk->ReadOnly,
            DataTransferLength,
            SrbStatus);
        break;
    case SCSIOP_MODE_SELECT:
    case SCSIOP_MODE_SELECT10:
        if (DiskModeSelectRequestsWriteCache(
                DataBuffer,
                transferLength,
                (Cdb->CDB6GENERIC.OperationCode == SCSIOP_MODE_SELECT10) ? 8u : 4u)) {
            *SrbStatus = SRB_STATUS_ERROR;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            DiskFillIllegalRequestSense(SenseInfoBuffer, SenseInfoBufferLength);
            break;
        }
        break;
    case SCSIOP_MEDIUM_REMOVAL:
        break;
    case SCSIOP_START_STOP_UNIT:
    {
        PUCHAR cdbBytes;

        cdbBytes = (PUCHAR)Cdb;
        if ((cdbBytes[4] & 0x02u) == 0u) {
            break;
        }

        /* NO_FLUSH=1 不要求先写完缓存，IMMED=1 要求立刻回状态：两种都不进入
           排空和接管，直接成功。EjectPending 置位后新写继续被拒绝，并保留到
           系统移除 unit 或 target 被重置；这里不清，避免系统随后的移除流程
           之间又接受写。 */
        if ((cdbBytes[4] & 0x04u) != 0u || (cdbBytes[1] & 0x01u) != 0u) {
            InterlockedExchange(&disk->EjectPending, 1);
            *DataTransferLength = 0;
            break;
        }

        /* LoEj=1 是系统弹出：交给 worker 先等在途写（含 denseMem 直写）
           排空，再让应用把 staging 接管到自己的缓冲（StopPending），收到
           AdoptStagingAck 才完成 SRB。排空超时或接管失败按弹出失败完成，
           设备保留；失败路径在完成 SRB 之前清 EjectPending，重试不会被
           上一次完成抹掉。 */
        if (DiskQueueAdoptEjectSrb(DeviceExtension, Srb, TargetId)) {
            *DataTransferLength = 0;
            *SrbStatus = SRB_STATUS_PENDING;
            return TRUE;
        }

        *SrbStatus = SRB_STATUS_ERROR;
        *ScsiStatus = SCSISTAT_CHECK_CONDITION;
        *DataTransferLength = 0;
        break;
    }
    case SCSIOP_SYNCHRONIZE_CACHE:
        if (DiskQueueFlushSrb(DeviceExtension, Srb, TargetId)) {
            *DataTransferLength = 0;
            *SrbStatus = SRB_STATUS_PENDING;
            return TRUE;
        }
        *SrbStatus = SRB_STATUS_ERROR;
        *ScsiStatus = SCSISTAT_CHECK_CONDITION;
        *DataTransferLength = 0;
        break;
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY16:
        DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength);
        break;
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        if (!DiskTryParseReadWriteCdb(disk, Cdb, transferLength, &lba, &blockCount)) {
            *SrbStatus = SRB_STATUS_INVALID_REQUEST;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            break;
        }

        /* A mapped media view serves the read in place, without a userspace
           round trip, and completes the SRB before returning. Without one the
           SRB keeps the batch-queue path below. */
        if (DiskMediaTryServe(
                DeviceExtension,
                Srb,
                TargetId,
                lba,
                transferLength,
                FALSE)) {
            return TRUE;
        }

        /* The SRB is marked pending before it is queued. DiskQueueReadSrb
           publishes it on PendingReads and then drains slots, so a read ack
           can reach DiskCompleteReadRequest and complete this SRB while the
           queue call is still running. Leaving the status at SUCCESS until the
           call returned let that completion find a SRB that did not look
           pending, and then let DiskHandleExecuteScsi complete it a second
           time. Marking it first keeps the SRB consistent for the whole time
           the queue owns it, which is also what the IOCTL path does. */
        *SrbStatus = SRB_STATUS_PENDING;
        status = DiskQueueReadSrb(DeviceExtension, Srb, TargetId, lba, blockCount, transferLength);
        if (NT_SUCCESS(status)) {
            return TRUE;
        }

        *SrbStatus = DiskMapQueueFailureToSrbStatus(status);
        *ScsiStatus = SCSISTAT_CHECK_CONDITION;
        *DataTransferLength = 0;
        break;
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        /* 弹出等待期间不再接收写。这里挡批量写；DiskMediaTryServe 在写
           队列锁内会再查一次同一字段，挡住直写。 */
        if (DiskIsEjectPending(disk)) {
            *SrbStatus = SRB_STATUS_ERROR;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            DiskFillAbortedCommandSense(SenseInfoBuffer, SenseInfoBufferLength);
            break;
        }
        if (DiskTryReturnPendingDataChangedUa(
            disk,
            TargetId,
            Cdb->CDB6GENERIC.OperationCode,
            "pre-check",
            SrbStatus,
            ScsiStatus,
            DataTransferLength,
            SenseInfoBuffer,
            SenseInfoBufferLength)) {
            break;
        }
        if (disk->ReadOnly) {
            *SrbStatus = SRB_STATUS_ERROR;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            DiskFillWriteProtectedSense(SenseInfoBuffer, SenseInfoBufferLength);
            break;
        }

        if (!DiskTryParseReadWriteCdb(disk, Cdb, transferLength, &lba, &blockCount)) {
            *SrbStatus = SRB_STATUS_INVALID_REQUEST;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            break;
        }

        if (DiskMediaTryServe(
                DeviceExtension,
                Srb,
                TargetId,
                lba,
                transferLength,
                TRUE)) {
            return TRUE;
        }
        *SrbStatus = SRB_STATUS_PENDING;
        status = DiskQueueWriteSrb(DeviceExtension, Srb, TargetId, lba, blockCount, transferLength);
        if (NT_SUCCESS(status)) {
            return TRUE;
        }

        if (status == STATUS_CANCELLED) {
            /* 入口检查和入队复查之间弹出了：按同样的拒绝状态返回。 */
            *SrbStatus = SRB_STATUS_ERROR;
            *ScsiStatus = SCSISTAT_CHECK_CONDITION;
            *DataTransferLength = 0;
            DiskFillAbortedCommandSense(SenseInfoBuffer, SenseInfoBufferLength);
            break;
        }

        *SrbStatus = DiskMapQueueFailureToSrbStatus(status);
        *ScsiStatus = SCSISTAT_CHECK_CONDITION;
        *DataTransferLength = 0;
        break;
    default:
        *DataTransferLength = 0;
        *SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    return FALSE;
}

