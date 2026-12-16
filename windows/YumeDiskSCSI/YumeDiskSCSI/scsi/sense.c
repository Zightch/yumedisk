/*++
    scsi/sense.c - SRB 状态映射与固定格式 sense。
--*/

#include "sense.h"

#define YD_SCSI_STATUS_GOOD            0x00
#define YD_SCSI_STATUS_CHECK_CONDITION 0x02

VOID
YdSrbFailSense(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR SrbStatus,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc,
    _In_ UCHAR Ascq)
{
    PVOID sense = SrbGetSenseInfoBuffer(Srb);
    UCHAR capacity = SrbGetSenseInfoBufferLength(Srb);
    UCHAR used = (capacity > 18) ? 18 : capacity;

    if ((sense != NULL) && (used >= 8)) {
        PUCHAR bytes = (PUCHAR)sense;

        RtlZeroMemory(bytes, used);
        bytes[0] = 0x70;
        bytes[2] = SenseKey;
        bytes[7] = (UCHAR)(used - 8);
        if (used > 12) {
            bytes[12] = Asc;
        }
        if (used > 13) {
            bytes[13] = Ascq;
        }

        SrbSetSrbStatus(Srb, (UCHAR)(SrbStatus | SRB_STATUS_AUTOSENSE_VALID));
    } else {
        SrbSetSrbStatus(Srb, SrbStatus);
    }

    SrbSetScsiStatus(Srb, YD_SCSI_STATUS_CHECK_CONDITION);
}

VOID
YdSrbSetStatus(
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status)
{
    if (NT_SUCCESS(Status)) {
        SrbSetSrbStatus(Srb, SRB_STATUS_SUCCESS);
        SrbSetScsiStatus(Srb, YD_SCSI_STATUS_GOOD);
        return;
    }

    switch (Status) {
    case STATUS_CANCELLED:
        /* 取消是中止，不是设备故障：ABORTED COMMAND。 */
        YdSrbFailSense(Srb, SRB_STATUS_ABORTED, 0x0B, 0x00, 0x00);
        break;

    case STATUS_IO_TIMEOUT:
        YdSrbFailSense(Srb, SRB_STATUS_TIMEOUT, 0x0B, 0x00, 0x00);
        break;

    case STATUS_UNABLE_TO_UNLOAD_MEDIA:
        /* ILLEGAL REQUEST / MEDIUM REMOVAL PREVENTED. */
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x05, 0x53, 0x02);
        break;

    case STATUS_INSUFFICIENT_RESOURCES:
        /* 宿主资源不足：返回 miniport 允许的状态，不冒充介质/硬件故障。 */
        YdSrbFailSense(Srb,
                       SRB_STATUS_INSUFFICIENT_RESOURCES,
                       0x0B,
                       0x00,
                       0x00);
        break;

    case STATUS_MEDIA_WRITE_PROTECTED:
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x07, 0x27, 0x00);
        break;

    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_NOT_FOUND:
        YdSrbFailSense(Srb, SRB_STATUS_NO_DEVICE, 0x02, 0x00, 0x00);
        break;

    case STATUS_DEVICE_NOT_READY:
        /* 媒体不在 / 单元已停止：LOGICAL UNIT NOT READY, MEDIUM NOT PRESENT。 */
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x02, 0x3A, 0x00);
        break;

    case STATUS_DEVICE_BUSY:
        /* Preparing 等不可服务窗口：按 SCSI BUSY 返回，系统稍后重试。 */
        SrbSetSrbStatus(Srb, SRB_STATUS_BUSY);
        SrbSetScsiStatus(Srb, 0x08);
        break;

    case STATUS_BUFFER_TOO_SMALL:
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_DEVICE_REQUEST:
        YdSrbFailSense(Srb, SRB_STATUS_INVALID_REQUEST, 0x05, 0x24, 0x00);
        break;

    default:
        YdSrbFailSense(Srb, SRB_STATUS_ERROR, 0x04, 0x00, 0x00);
        break;
    }
}

VOID
YdSrbNotifyComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb)
{
    StorPortNotification(RequestComplete, Adapter->StorPortHandle, Srb);
}

VOID
YdSrbComplete(
    _Inout_ YD_ADAPTER *Adapter,
    _Inout_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status)
{
    YdSrbSetStatus(Srb, Status);
    StorPortNotification(RequestComplete, Adapter->StorPortHandle, Srb);
}
