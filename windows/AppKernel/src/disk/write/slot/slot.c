#include "disk/write/slot/slot.h"

#include "disk/state/state.h"
#include "disk/write/track/track.h"

static AK_STATUS AkDiskValidateWriteSlotHeader(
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

static AK_STATUS AkDiskStageWriteSlot(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_context,
    const YUMEDISK_WRITE_SLOT_HEADER* header)
{
    AK_WRITE_OP write_op;
    AK_STATUS status;
    AK_STATUS existing_final_status;
    void* replacement_buffer;

    if ((disk == NULL) || (header == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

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

    replacement_buffer = NULL;
    status = disk->DiskOps.stage_write(
        disk->DiskCtx,
        &write_op,
        slot_context->SlotBuffer,
        slot_context->SlotBufferCapacity,
        header->DataLength == 0u ? NULL : header->Data,
        header->DataLength,
        &replacement_buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    /* The host took the buffer the miniport just filled; the slot needs a new
       one before it can be posted again. */
    if (replacement_buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    slot_context->SlotBuffer = (BYTE*)replacement_buffer;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskInitializeWriteSlotContext(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_context,
    UINT32 slot_capacity)
{
    AK_STATUS status;

    (void)memset(slot_context, 0, sizeof(*slot_context));

    status = AkProtocolMessageAllocate(
        YumeDiskCommandPostWriteSlot,
        0u,
        0u,
        &slot_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&slot_context->RequestBuffer);
        return status;
    }

    /* The host owns these buffers: `stage_write` takes the one a completed
       write filled and hands back a replacement, so the payload never gets
       copied on its way to staging. */
    slot_context->SlotBuffer = (BYTE*)disk->DiskOps.acquire_write_slot_buffer(
        disk->DiskCtx,
        slot_capacity);
    if (slot_context->SlotBuffer == NULL) {
        AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
        AkProtocolMessageRelease(&slot_context->RequestBuffer);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    slot_context->SlotBufferCapacity = slot_capacity;
    return AK_STATUS_SUCCESS;
}

void AkDiskDestroyWriteSlotContext(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_context)
{
    if (slot_context == NULL) {
        return;
    }

    if ((disk != NULL) && (slot_context->SlotBuffer != NULL)) {
        disk->DiskOps.release_write_slot_buffer(
            disk->DiskCtx,
            slot_context->SlotBuffer,
            slot_context->SlotBufferCapacity);
    }
    slot_context->SlotBuffer = NULL;
    slot_context->SlotBufferCapacity = 0u;
    AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
    AkProtocolMessageRelease(&slot_context->RequestBuffer);
}
AK_STATUS AkDiskPostWriteSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    UINT64 slot_id;

    slot_id = AkSessionAllocateTxId(disk->Session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    slot_context->SlotId = slot_id;
    /* Nothing to clear: the miniport writes the whole header and the payload
       it was given, and nothing on this side reads a byte past DataLength. */

    status = AkProtocolPreparePostWriteSlot(
        &slot_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        slot_id);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        return status;
    }

    AkDiskRecordWriteSlotPost(disk);
    slot_context->PostTick = AkDiskProbeTicks();
    status = AkProtocolAsyncIoBegin(
        control_file,
        slot_context->RequestBuffer.Message,
        slot_context->RequestBuffer.Size,
        slot_context->SlotBuffer,
        slot_context->SlotBufferCapacity,
        &slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        if (AkDiskIsRecoverableSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    slot_context->Active = TRUE;
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskHandleWriteSlotCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_SLOT_CONTEXT* slot_context,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    const YUMEDISK_WRITE_SLOT_HEADER* slot_header;
    YUMEDISK_WRITE_ACK_RANGE range;
    UINT64 stage_start;
    UINT64 completion_rt;
    UINT64 completion_tick;

    slot_context->Active = FALSE;
    slot_context->SlotId = 0ull;

    completion_tick = AkDiskProbeTicks();
    completion_rt = (slot_context->PostTick != 0ull)
        ? (completion_tick - slot_context->PostTick)
        : 0ull;
    slot_context->PostTick = 0ull;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &slot_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;
    slot_header = (const YUMEDISK_WRITE_SLOT_HEADER*)slot_context->SlotBuffer;
    status = AkDiskValidateWriteSlotHeader(disk, slot_header, slot_context->SlotBufferCapacity);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordProtocolFailure(disk, status);
        return AK_STATUS_SUCCESS;
    }

    /* 只有真正被驱动填了数据的槽才算一次往返；空槽一直挂到收盘时才取消。 */
    if ((out_rt_ticks != NULL) && (slot_header->DataLength != 0u)) {
        *out_rt_ticks += completion_rt;
    }

    /* A successful stage hands the buffer to the host, so read what the ack
       needs from the header before the slot lets go of it. */
    range.EventId = slot_header->EventId;
    range.SeqBase = slot_header->Seq;
    stage_start = AkDiskProbeTicks();
    status = AkDiskStageWriteSlot(disk, slot_context, slot_header);
    if (out_stage_ticks != NULL) {
        *out_stage_ticks += AkDiskProbeTicks() - stage_start;
    }
    range.SeqCount = 1u;
    range.IoStatus = status;
    range.Reserved = 0u;

    status = AkDiskEnqueueWriteAckRange(disk, &range);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AkDiskRecordWriteSlotCompletion(disk);
    return AK_STATUS_SUCCESS;
}

/* 批里的槽不是本进程的池缓冲，而 stage_write 会拿走传进去的那块内存，
   所以走暂存路径时先把整槽（头 + 数据）拷进一块池缓冲再交给它，回手把它
   还回来的替换缓冲直接放回池里：池的进出正好抵消，真正的位移只发生在 4K
   级的数据上。

   宿主能直接给出媒体地址时（`write_target`）两条拷贝都省掉：槽载荷原地
   留在批缓冲里，地址随 ack 交给微端口，由微端口在结算 ack 时拷进媒体。 */
static AK_STATUS AkDiskStageFilledWriteSlot(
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

        status = disk->DiskOps.write_target(disk->DiskCtx, &write_op, &target);
        if ((status == AK_STATUS_SUCCESS) && (target != NULL)) {
            *out_target = target;
            return AK_STATUS_SUCCESS;
        }
        if (status != AK_STATUS_NOT_SUPPORTED) {
            return status;
        }
    }

    capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + header->DataLength);
    buffer = disk->DiskOps.acquire_write_slot_buffer(disk->DiskCtx, capacity);
    if (buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    (void)memcpy(buffer, header, (size_t)capacity);

    replacement = NULL;
    status = disk->DiskOps.stage_write(
        disk->DiskCtx,
        &write_op,
        buffer,
        capacity,
        (BYTE*)buffer + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
        header->DataLength,
        &replacement);
    if (status != AK_STATUS_SUCCESS) {
        disk->DiskOps.release_write_slot_buffer(disk->DiskCtx, buffer, capacity);
        return status;
    }

    if (replacement != NULL) {
        disk->DiskOps.release_write_slot_buffer(disk->DiskCtx, replacement, capacity);
    }

    return AK_STATUS_SUCCESS;
}

static UINT32 AkDiskWriteBatchBufferSize(
    UINT32 slot_count,
    UINT32 slot_capacity)
{
    UINT64 size;

    size = YUMEDISK_WRITE_BATCH_SIZE(slot_count, slot_capacity);
    if (size > (UINT64)MAXDWORD) {
        return 0u;
    }

    return (UINT32)size;
}

AK_STATUS AkDiskInitializeWriteBatchContext(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id)
{
    AK_STATUS status;
    UINT32 capacity;

    if ((batch_context == NULL) || (slot_count == 0u) ||
        (slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
        (slot_capacity < (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(batch_context, 0, sizeof(*batch_context));

    capacity = AkDiskWriteBatchBufferSize(slot_count, slot_capacity);
    if (capacity == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    batch_context->Buffer = (BYTE*)AkAllocZero(capacity);
    if (batch_context->Buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    batch_context->BufferCapacity = capacity;
    batch_context->SlotCount = slot_count;
    batch_context->SlotCapacity = slot_capacity;
    batch_context->GroupId = group_id;

    /* The request body carries the header plus the acks piggybacked on it, so
       the buffer is sized for the largest ack set a post can carry. */
    status = AkProtocolMessageAllocate(
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_BASE_SIZE,
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS),
        &batch_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        AkFree(batch_context->Buffer);
        batch_context->Buffer = NULL;
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&batch_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&batch_context->RequestBuffer);
        AkFree(batch_context->Buffer);
        batch_context->Buffer = NULL;
        return status;
    }

    return AK_STATUS_SUCCESS;
}

void AkDiskDestroyWriteBatchContext(
    AK_WRITE_BATCH_CONTEXT* batch_context)
{
    if (batch_context == NULL) {
        return;
    }

    AkProtocolAsyncIoDestroy(&batch_context->AsyncIo);
    AkProtocolMessageRelease(&batch_context->RequestBuffer);
    AkFree(batch_context->Buffer);
    batch_context->Buffer = NULL;
    batch_context->BufferCapacity = 0u;
}

AK_STATUS AkDiskPostWriteBatchAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32 slot_count)
{
    AK_STATUS status;
    UINT64 batch_id;
    UINT64 required;

    if ((batch_context == NULL) || (slot_count == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (slot_count > batch_context->SlotCount) {
        slot_count = batch_context->SlotCount;
    }

    required = YUMEDISK_WRITE_BATCH_SIZE(slot_count, batch_context->SlotCapacity);
    if (required > (UINT64)batch_context->BufferCapacity) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    batch_id = AkSessionAllocateTxId(disk->Session);
    if (batch_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    batch_context->BatchId = batch_id;
    batch_context->PostedSlotCount = slot_count;

    status = AkProtocolPrepareWriteBatch(
        &batch_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        batch_id,
        slot_count,
        batch_context->SlotCapacity,
        batch_context->GroupId,
        batch_context->Acks,
        batch_context->AckCount);
    if (status != AK_STATUS_SUCCESS) {
        batch_context->BatchId = 0ull;
        return status;
    }

    batch_context->PostTick = AkDiskProbeTicks();
    status = AkProtocolAsyncIoBegin(
        control_file,
        batch_context->RequestBuffer.Message,
        batch_context->RequestBuffer.Size,
        batch_context->Buffer,
        batch_context->BufferCapacity,
        &batch_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        batch_context->BatchId = 0ull;
        if (AkDiskIsRecoverableSlotStatus(status)) {
            /* The acks were not delivered: keep them for the retry. */
            batch_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    /* Delivered: the miniport settled these acks before it posted the slots.
       Keep the direct-copy count with the post so the media ranges stay held
       against read source leases until this post completes. */
    batch_context->PostedDirectCount = batch_context->AckDirectCount;
    batch_context->AckDirectCount = 0u;
    batch_context->AckCount = 0u;
    batch_context->Active = TRUE;
    batch_context->RetryTick = 0u;
    AkDiskRecordWriteSlotPost(disk);
    return AK_STATUS_SUCCESS;
}

/* Drops every media hold this context still owns. Used on the completion path
   for the posted acks only (see AkDiskHandleWriteBatchCompletion); teardown
   calls it for the whole context so a post cancelled at shutdown, or an ack
   that never made it into a post, cannot leave a hold counted forever. */
void AkDiskReleaseWriteBatchTargets(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    BOOLEAN include_staged)
{
    UINT32 target_count;

    if ((disk == NULL) || (batch_context == NULL)) {
        return;
    }

    target_count = batch_context->PostedDirectCount;
    batch_context->PostedDirectCount = 0u;
    if (include_staged) {
        target_count += batch_context->AckDirectCount;
        batch_context->AckDirectCount = 0u;
    }
    if ((target_count == 0u) ||
        (disk->DiskOps.release_write_targets == NULL) ||
        (disk->DiskCtx == NULL)) {
        return;
    }

    disk->DiskOps.release_write_targets(disk->DiskCtx, target_count);
}

void AkDiskCancelActiveWriteBatch(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* batch_context)
{
    if ((batch_context == NULL) || !batch_context->Active ||
        (batch_context->BatchId == 0ull)) {
        return;
    }

    (void)AkProtocolCancelSlot(
        control_file,
        session_id,
        disk->Params.TargetId,
        YumeDiskSlotTypeWrite,
        batch_context->BatchId);
}

AK_STATUS AkDiskHandleWriteBatchCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32* out_filled_count,
    UINT32* out_pending_count,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    const YUMEDISK_WRITE_BATCH_RESULT* result;
    UINT32 filled_count;
    UINT32 pending_count;
    UINT32 index;
    UINT64 completion_rt;

    batch_context->Active = FALSE;
    batch_context->BatchId = 0ull;
    /* Only a post that actually went out sets Active, and going out cleared the
       acks it carried. Anything left here would be a stale duplicate. */
    batch_context->AckCount = 0u;

    completion_rt = (batch_context->PostTick != 0ull)
        ? (AkDiskProbeTicks() - batch_context->PostTick)
        : 0ull;
    batch_context->PostTick = 0ull;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &batch_context->AsyncIo,
        &bytes_transferred);
    /* The post that carried these direct acks is done, so the miniport has
       already copied their payloads into media (or never will). Either way the
       ranges may take read source leases again. Acks staged after that post
       keep their holds: their copy happens on the next post. */
    AkDiskReleaseWriteBatchTargets(disk, batch_context, FALSE);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableSlotStatus(status)) {
            batch_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;
    result = (const YUMEDISK_WRITE_BATCH_RESULT*)batch_context->Buffer;
    filled_count = result->FilledCount;
    pending_count = result->PendingWriteCount;
    if (filled_count > batch_context->PostedSlotCount) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        filled_count = batch_context->PostedSlotCount;
    }
    if (result->AckFailureCount != 0u) {
        /* The miniport rejected a piggybacked ack; its bookkeeping and ours
           disagree, which is a protocol break, not a write failure. */
        AkDiskRecordProtocolFailure(disk, (AK_STATUS)result->AckFailureStatus);
    }

    if (out_filled_count != NULL) {
        *out_filled_count = filled_count;
    }
    if (out_pending_count != NULL) {
        *out_pending_count = pending_count;
    }
    if ((out_rt_ticks != NULL) && (filled_count != 0u)) {
        *out_rt_ticks += completion_rt;
    }

    for (index = 0u; index < filled_count; ++index) {
        const YUMEDISK_WRITE_SLOT_HEADER* header;
        YUMEDISK_WRITE_ACK_RANGE range;
        UINT64 stage_start;
        void* direct_target;

        header = (const YUMEDISK_WRITE_SLOT_HEADER*)(batch_context->Buffer +
            YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
            ((UINT64)index * (UINT64)batch_context->SlotCapacity));
        status = AkDiskValidateWriteSlotHeader(disk, header, batch_context->SlotCapacity);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, status);
            continue;
        }

        (void)memset(&range, 0, sizeof(range));
        range.EventId = header->EventId;
        range.SeqBase = header->Seq;
        direct_target = NULL;
        stage_start = AkDiskProbeTicks();
        status = AkDiskStageFilledWriteSlot(disk, header, &direct_target);
        if (out_stage_ticks != NULL) {
            *out_stage_ticks += AkDiskProbeTicks() - stage_start;
        }
        range.SeqCount = 1u;
        range.IoStatus = status;
        if ((status == AK_STATUS_SUCCESS) && (direct_target != NULL)) {
            /* Payload stays in the batch buffer; the miniport copies it into
               media while settling this ack, before the SRB completes. */
            range.Flags = YUMEDISK_WRITE_ACK_FLAG_DIRECT;
            range.SourceVa = (UINT64)(ULONG_PTR)(
                (const BYTE*)header + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE);
            range.MediaVa = (UINT64)(ULONG_PTR)direct_target;
            range.DataLength = header->DataLength;
            batch_context->AckDirectCount += 1u;
        }

        /* The bytes are in the backing store, so the app-side write event is
           final for this range; the miniport only needs to learn it to release
           the SRB, and it learns it on this context's next post. */
        status = AkDiskApplyWriteAckResult(disk, &range, status);
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }

        if (batch_context->AckCount >= (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS) {
            AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
            return AK_STATUS_INVALID_PARAMETER;
        }
        batch_context->Acks[batch_context->AckCount] = range;
        batch_context->AckCount += 1u;

        AkDiskRecordWriteSlotCompletion(disk);
    }

    return AK_STATUS_SUCCESS;
}

/* AIMD 与读路径同构：冲刷带回的槽数少于本次投递数，说明批比真实并发大；
   驱动在填满时回报还有排队写，才说明批小了。缓冲按最大批分配，收缩/回升
   只改每轮投递的槽数。 */
void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count)
{
    LONG desired;
    LONG current;

    if (observed_slot_count == 0u) {
        return;
    }

    desired = (LONG)((observed_slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS)
        ? (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS
        : observed_slot_count);

    current = disk->WriteBatchSlotCount;
    /* 一次最多砍一半：冲刷可能刚好逮到一个只落了一笔写的批，把批直接砍到
       1 会让下一个满批又立刻把它长回去，来回振荡。 */
    if (desired < (current / 2)) {
        desired = current / 2;
    }
    if (desired < 1) {
        desired = 1;
    }
    while ((current > desired) &&
           (InterlockedCompareExchange(&disk->WriteBatchSlotCount, desired, current) != current)) {
        current = disk->WriteBatchSlotCount;
    }
}

void AkDiskGrowWriteBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count)
{
    UINT32 workers;
    UINT32 target;
    LONG current;
    LONG desired;
    UINT64 now;

    if ((cap <= 0) || (pending_count == 0u)) {
        return;
    }

    workers = (UINT32)disk->Params.WriteWorkerCount;
    if (workers == 0u) {
        workers = 1u;
    }

    now = AkDiskProbeTicks();
    if (now < (UINT64)disk->WriteBatchGrowTick) {
        return;
    }

    current = disk->WriteBatchSlotCount;
    if ((current <= 0) || (current >= cap)) {
        return;
    }

    /* 每批槽数的目标是「全部排队写平均分给每个 worker 的批」。驱动现在把写
       轮转着投进所有已投批，只有槽数 × worker 数 ≈ offered depth 时每批才都
       能同时填满、并行完成：槽数小了装不下并发，大了就永远等不到凑满，只能
       靠冲刷超时收摊。Q8 时 pending 恰好 8，旧规则会把批长到 10 槽，每次冲刷
       才收 8 个槽，吞吐塌到每秒几百；按均分目标则保持 2 槽 × 4 批 = 8。 */
    target = (pending_count + workers - 1u) / workers;
    if (target == 0u) {
        target = 1u;
    }
    if (target > (UINT32)cap) {
        target = (UINT32)cap;
    }
    if ((LONG)target <= current) {
        return;
    }

    desired = (LONG)target;

    if (InterlockedCompareExchange(&disk->WriteBatchSlotCount, desired, current) == current) {
        InterlockedExchange64(
            &disk->WriteBatchGrowTick,
            (LONG64)(now + (AkDiskProbeTicksPerSecond() / 100u)));
    }
}

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk)
{
    UINT64 now;
    UINT64 interval;
    LONG64 previous;

    now = AkDiskProbeTicks();
    interval = (AkDiskProbeTicksPerSecond() / 1000u) * (UINT64)AK_DISK_SLOT_ENGINE_POLL_MS;

    for (;;) {
        previous = disk->WriteFlushTick;
        if ((previous != 0) && (now < ((UINT64)previous + interval))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(&disk->WriteFlushTick, (LONG64)now, previous) == previous) {
            return TRUE;
        }
    }
}

LONG AkDiskInitialWriteBatchSlots(
    const AK_DISK_PARAMS* params)
{
    UINT32 slot_count;

    slot_count = AkDiskCeilDivU32(params->QueueDepth, params->WriteWorkerCount);
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) {
        slot_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS;
    }

    return (LONG)slot_count;
}

#define AK_WRITE_BATCH_INITIAL_MAX_SLOTS 8u

LONG AkDiskInitialWriteBatchActiveSlots(
    const AK_DISK_PARAMS* params)
{
    LONG capacity;

    capacity = AkDiskInitialWriteBatchSlots(params);
    if (capacity > (LONG)AK_WRITE_BATCH_INITIAL_MAX_SLOTS) {
        return (LONG)AK_WRITE_BATCH_INITIAL_MAX_SLOTS;
    }

    return capacity;
}

AK_STATUS AkDiskApplyWriteAckResult(
    AK_DISK* disk,
    const YUMEDISK_WRITE_ACK_RANGE* range,
    AK_STATUS range_status)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_STATUS status;
    BOOLEAN remove_record;
    AK_WRITE_EVENT_RECORD** link;
    AK_STATUS final_status;
    BOOLEAN final_failed;

    if ((disk == NULL) || (range == NULL) || (range->EventId == 0ull) ||
        (range->SeqCount == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->WriteTrackLock);

    record = AkDiskFindActiveWriteEventLocked(disk, range->EventId);
    if (record == NULL) {
        record = AkDiskFindFinalizedWriteEventLocked(disk, range->EventId);
        if (record != NULL) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_SUCCESS;
        }

        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_NOT_FOUND;
    }

    if ((UINT64)range->SeqBase + (UINT64)range->SeqCount > (UINT64)record->TotalSeq) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (!record->FinalResponseQueued) {
        if (range_status != AK_STATUS_SUCCESS) {
            record->FinalFailed = TRUE;
            record->FinalStatus = range_status;
        }

        record->AckedSeqCount += range->SeqCount;
        if (record->AckedSeqCount > record->TotalSeq) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_INVALID_PARAMETER;
        }
    }

    remove_record = FALSE;
    final_failed = FALSE;
    final_status = AK_STATUS_SUCCESS;

    if (!record->FinalResponseQueued) {
        if (record->FinalFailed) {
            final_failed = TRUE;
            final_status = record->FinalStatus;
            status = AkDiskFinalizeWriteEventLocked(disk, record, final_status, TRUE);
            if (status != AK_STATUS_SUCCESS) {
                ReleaseSRWLockExclusive(&disk->WriteTrackLock);
                return status;
            }
            remove_record = TRUE;
        } else if (record->AckedSeqCount == record->TotalSeq) {
            status = AkDiskFinalizeWriteEventLocked(disk, record, AK_STATUS_SUCCESS, FALSE);
            if (status != AK_STATUS_SUCCESS) {
                ReleaseSRWLockExclusive(&disk->WriteTrackLock);
                return status;
            }
            remove_record = TRUE;
        }
    } else {
        remove_record = TRUE;
        final_failed = record->FinalFailed;
        final_status = record->FinalStatus;
    }

    if (!remove_record) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_SUCCESS;
    }

    link = &disk->ActiveWriteEvents;
    while (*link != NULL) {
        if (*link == record) {
            *link = record->Next;
            break;
        }
        link = &(*link)->Next;
    }

    status = AkDiskRememberFinalizedWriteEventLocked(
        disk,
        record->EventId,
        record->TotalSeq,
        final_status,
        final_failed);
    AkFree(record);
    ReleaseSRWLockExclusive(&disk->WriteTrackLock);
    return status;
}
void AkDiskCancelActiveWriteSlots(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    for (index = 0u; index < slot_count; ++index) {
        if (slot_contexts[index].Active && (slot_contexts[index].SlotId != 0ull)) {
            (void)AkProtocolCancelSlot(
                control_file,
                session_id,
                disk->Params.TargetId,
                YumeDiskSlotTypeWrite,
                slot_contexts[index].SlotId);
        }
    }
}
void AkDiskCloseWriteContexts(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    if (slot_contexts == NULL) {
        return;
    }

    for (index = 0u; index < slot_count; ++index) {
        AkDiskDestroyWriteSlotContext(disk, &slot_contexts[index]);
    }
}

AK_STATUS AkDiskDrainCompletedWritePlane(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context,
    BOOLEAN* out_drained,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks,
    UINT32* out_completed_count)
{
    UINT32 index;
    BOOLEAN progressed;
    BOOLEAN drained;
    UINT32 completed_count;

    completed_count = 0u;

    if (out_drained != NULL) {
        *out_drained = FALSE;
    }

    drained = FALSE;

    do {
        progressed = FALSE;

        if ((ack_context != NULL) && ack_context->Active &&
            (WaitForSingleObject(ack_context->AsyncIo.Overlapped.hEvent, 0u) == WAIT_OBJECT_0)) {
            AK_STATUS completion_status;

            completion_status = AkDiskHandleWriteAckFlushCompletion(disk, control_file, ack_context);
            if (completion_status != AK_STATUS_SUCCESS) {
                return completion_status;
            }

            progressed = TRUE;
        }

        for (index = 0u; index < slot_count; ++index) {
            AK_STATUS completion_status;

            if (!slot_contexts[index].Active) {
                continue;
            }

            if (WaitForSingleObject(slot_contexts[index].AsyncIo.Overlapped.hEvent, 0u) != WAIT_OBJECT_0) {
                continue;
            }

            completion_status = AkDiskHandleWriteSlotCompletion(
                disk,
                control_file,
                &slot_contexts[index],
                out_rt_ticks,
                out_stage_ticks);
            if (completion_status != AK_STATUS_SUCCESS) {
                return completion_status;
            }

            completed_count += 1u;
            progressed = TRUE;
        }

        if (progressed) {
            drained = TRUE;
        }
    } while (progressed);

    if (out_drained != NULL) {
        *out_drained = drained;
    }
    if (out_completed_count != NULL) {
        *out_completed_count += completed_count;
    }

    return AK_STATUS_SUCCESS;
}
