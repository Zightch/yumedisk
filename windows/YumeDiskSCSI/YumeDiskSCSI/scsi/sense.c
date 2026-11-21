#include "internal.h"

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
