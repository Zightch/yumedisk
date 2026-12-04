#include "disk/write/slot/stage.h"

#include "disk/write/track/track.h"

AK_STATUS AkDiskValidateWriteSlotHeader(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    UINT32 slot_capacity)
{
    if ((header == NULL) || (header->EventId == 0ull) ||
        (header->TargetId != disk->Params.TargetId) ||
        (header->TotalSeq == 0u) ||
        (header->Seq >= header->TotalSeq) ||
        (header->DataLength > (slot_capacity - YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) ||
        ((header->ByteOffsetInWrite % disk->Params.SectorSize) != 0u) ||
        ((header->DataLength != 0u) &&
         ((header->DataLength % disk->Params.SectorSize) != 0u))) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

/* 批里的槽不是本进程的池缓冲，而 stage_write 会拿走传进去的那块内存，
   所以走暂存路径时先把整槽（头 + 数据）拷进一块池缓冲再交给它，回手把它
   还回来的替换缓冲直接放回池里：池的进出正好抵消，真正的位移只发生在 4K
   级的数据上。

   宿主能直接给出媒体地址时（`write_target`）两条拷贝都省掉：槽载荷原地
   留在批缓冲里，地址随 ack 交给微端口，由微端口在结算 ack 时拷进媒体。 */
/* 槽缓冲的归还不受停机闸门限制：闸门关闭说明正在拆盘，已借出的缓冲仍然
   必须还给宿主，否则宿主的缓冲计数回不到零。 */
static void AkDiskReleaseWriteSlotBuffer(
    AK_DISK* disk,
    void* buffer,
    UINT32 capacity)
{
    if ((disk == NULL) || (buffer == NULL) ||
        (disk->DiskOps.release_write_slot_buffer == NULL) ||
        (disk->DiskCtx == NULL)) {
        return;
    }

    if (!AkDiskEnterHostCallbackMustRun(disk)) {
        return;
    }

    disk->DiskOps.release_write_slot_buffer(disk->DiskCtx, buffer, capacity);
    AkDiskLeaveHostCallback(disk);
}

AK_STATUS AkDiskStageFilledWriteSlot(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    void** out_target)
{
    AK_WRITE_OP write_op;
    AK_STATUS status;
    AK_STATUS existing_final_status;
    void* buffer;
    void* replacement;
    UINT32 capacity;

    *out_target = NULL;

    status = AkDiskEnsureWriteEventTracked(
        disk,
        header->EventId,
        header->TotalSeq,
        &existing_final_status);
    if (status == AK_STATUS_ALREADY_EXISTS) {
        return existing_final_status == AK_STATUS_SUCCESS ?
            AK_STATUS_CANCELLED : existing_final_status;
    }
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    (void)memset(&write_op, 0, sizeof(write_op));
    write_op.TargetId = disk->Params.TargetId;
    write_op.DiskRuntimeId = disk->State.DiskRuntimeId;
    write_op.EventId = header->EventId;
    write_op.Seq = header->Seq;
    write_op.TotalSeq = header->TotalSeq;
    write_op.Lba = header->Lba;
    write_op.OffsetBytes = header->Lba * (UINT64)disk->Params.SectorSize;
    write_op.ByteOffsetInWrite = header->ByteOffsetInWrite;
    write_op.DataLength = header->DataLength;
    write_op.Flags = header->Flags;

    if (disk->DiskOps.write_target != NULL) {
        void* target = NULL;

        if (!AkDiskEnterHostCallback(disk)) {
            return AK_STATUS_DEVICE_NOT_READY;
        }
        status = disk->DiskOps.write_target(disk->DiskCtx, &write_op, &target);
        AkDiskLeaveHostCallback(disk);
        if ((status == AK_STATUS_SUCCESS) && (target != NULL)) {
            *out_target = target;
            return AK_STATUS_SUCCESS;
        }
        if (status != AK_STATUS_NOT_SUPPORTED) {
            return status;
        }
    }

    capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + header->DataLength);
    if (!AkDiskEnterHostCallback(disk)) {
        return AK_STATUS_DEVICE_NOT_READY;
    }
    buffer = disk->DiskOps.acquire_write_slot_buffer(disk->DiskCtx, capacity);
    AkDiskLeaveHostCallback(disk);
    if (buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    (void)memcpy(buffer, header, (size_t)capacity);

    replacement = NULL;
    if (!AkDiskEnterHostCallback(disk)) {
        AkDiskReleaseWriteSlotBuffer(disk, buffer, capacity);
        return AK_STATUS_DEVICE_NOT_READY;
    }
    status = disk->DiskOps.stage_write(
        disk->DiskCtx,
        &write_op,
        buffer,
        capacity,
        (BYTE*)buffer + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
        header->DataLength,
        &replacement);
    AkDiskLeaveHostCallback(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskReleaseWriteSlotBuffer(disk, buffer, capacity);
        return status;
    }

    if (replacement != NULL) {
        AkDiskReleaseWriteSlotBuffer(disk, replacement, capacity);
    }

    return AK_STATUS_SUCCESS;
}
