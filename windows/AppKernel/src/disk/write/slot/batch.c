#include "disk/write/slot/batch.h"

#include "disk/state/state.h"
#include "disk/write/slot/finalize.h"
#include "disk/write/slot/stage.h"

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
