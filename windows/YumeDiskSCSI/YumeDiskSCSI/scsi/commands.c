#include "internal.h"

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
            /* Two page codes follow the 4-byte header; the buffer must hold the
               header plus both of them before either is written. */
            supportedPages.PageLength = 2;
            returnLength = (ULONG)(sizeof(supportedPages) + supportedPages.PageLength);

            if (TransferLength < returnLength) {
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
