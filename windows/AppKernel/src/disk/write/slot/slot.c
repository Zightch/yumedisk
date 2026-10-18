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
    AK_WRITE_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    const YUMEDISK_WRITE_SLOT_HEADER* slot_header;
    YUMEDISK_WRITE_ACK_RANGE range;

    slot_context->Active = FALSE;
    slot_context->SlotId = 0ull;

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

    /* A successful stage hands the buffer to the host, so read what the ack
       needs from the header before the slot lets go of it. */
    range.EventId = slot_header->EventId;
    range.SeqBase = slot_header->Seq;
    status = AkDiskStageWriteSlot(disk, slot_context, slot_header);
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
    BOOLEAN* out_drained)
{
    UINT32 index;
    BOOLEAN progressed;
    BOOLEAN drained;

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

            completion_status = AkDiskHandleWriteSlotCompletion(disk, control_file, &slot_contexts[index]);
            if (completion_status != AK_STATUS_SUCCESS) {
                return completion_status;
            }

            progressed = TRUE;
        }

        if (progressed) {
            drained = TRUE;
        }
    } while (progressed);

    if (out_drained != NULL) {
        *out_drained = drained;
    }

    return AK_STATUS_SUCCESS;
}
