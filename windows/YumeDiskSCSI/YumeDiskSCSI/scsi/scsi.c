#include "internal.h"

#include "..\media\media.h"
#include "..\queue\event\event.h"
#include "..\queue\lifecycle\lifecycle.h"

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
    {
        KIRQL oldIrql;

        /* 系统开始枚举这个实例：此后到达的移除通知才可能属于新盘。
           PnP / SCSI 请求都不带实例号，这条契约是 SystemConfirmed 归属
           判断的唯一依据；置位与 CreateDisk 的复位（在 InstanceLock 内清 0）
           用同一把锁串行，读方也在同一把锁内连同实例号一起取快照。 */
        KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
        InterlockedExchange(&disk->SystemConfirmed, 1);
        KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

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
    }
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
           上一次完成抹掉。入队前先建立 pending 状态：worker 在这笔调用返回
           之前就可能完成 SRB，调用方不能在返回后再写它的字段。 */
        *DataTransferLength = 0;
        *SrbStatus = SRB_STATUS_PENDING;
        if (DiskQueueAdoptEjectSrb(DeviceExtension, Srb, TargetId)) {
            return TRUE;
        }

        *SrbStatus = SRB_STATUS_ERROR;
        *ScsiStatus = SCSISTAT_CHECK_CONDITION;
        *DataTransferLength = 0;
        break;
    }
    case SCSIOP_SYNCHRONIZE_CACHE:
        /* 同上：flush 交给常驻 worker，入队前先写 pending。 */
        *DataTransferLength = 0;
        *SrbStatus = SRB_STATUS_PENDING;
        if (DiskQueueFlushSrb(DeviceExtension, Srb, TargetId)) {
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
