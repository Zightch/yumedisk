#include "data/write.h"

#include "data/tuning.h"
#include "data/write_event.h"

void AkDiskLogWriteProbe(
    AK_DISK* disk)
{
    AK_SESSION* session;
    LONG64 completions;
    LONG64 filled_slots;
    LONG64 posted_slots;
    LONG64 posted_hist[4];
    LONG64 filled_hist[4];
    LONG64 grow;
    LONG64 shrink;
    LONG64 active_last;
    LONG64 active_max;

    if ((disk == NULL) || !AkProbeEnabled()) {
        return;
    }
    session = disk->Session;
    if ((session == NULL) || (session->LogFn == NULL)) {
        return;
    }

    completions = (LONG64)AkAtomicRead64(&disk->WriteProbeCompletions);
    filled_slots = (LONG64)AkAtomicRead64(&disk->WriteProbeFilled);
    posted_slots = (LONG64)AkAtomicRead64(&disk->WriteProbePosted);
    posted_hist[0] = (LONG64)AkAtomicRead64(&disk->WriteProbePostedHist[0]);
    posted_hist[1] = (LONG64)AkAtomicRead64(&disk->WriteProbePostedHist[1]);
    posted_hist[2] = (LONG64)AkAtomicRead64(&disk->WriteProbePostedHist[2]);
    posted_hist[3] = (LONG64)AkAtomicRead64(&disk->WriteProbePostedHist[3]);
    filled_hist[0] = (LONG64)AkAtomicRead64(&disk->WriteProbeFilledHist[0]);
    filled_hist[1] = (LONG64)AkAtomicRead64(&disk->WriteProbeFilledHist[1]);
    filled_hist[2] = (LONG64)AkAtomicRead64(&disk->WriteProbeFilledHist[2]);
    filled_hist[3] = (LONG64)AkAtomicRead64(&disk->WriteProbeFilledHist[3]);
    grow = (LONG64)AkAtomicRead64(&disk->WriteProbeGrow);
    shrink = (LONG64)AkAtomicRead64(&disk->WriteProbeShrink);
    active_last = (LONG64)AkAtomicRead64(&disk->WriteProbeActive);
    active_max = (LONG64)AkAtomicRead64(&disk->WriteProbeActiveMax);

    AkLogWrite(
        session->LogFn,
        session->LogCtx,
        AK_LOG_INFO,
        "[ak] write-probe target=%u wcompletions=%lld wfilled=%lld wposted=%lld "
        "wposthist=%lld/%lld/%lld/%lld wfillhist=%lld/%lld/%lld/%lld "
        "wgrow=%lld wshrink=%lld wactive=%lld/%lld",
        disk->Handle,
        (long long)completions,
        (long long)filled_slots,
        (long long)posted_slots,
        (long long)posted_hist[0],
        (long long)posted_hist[1],
        (long long)posted_hist[2],
        (long long)posted_hist[3],
        (long long)filled_hist[0],
        (long long)filled_hist[1],
        (long long)filled_hist[2],
        (long long)filled_hist[3],
        (long long)grow,
        (long long)shrink,
        (long long)active_last,
        (long long)active_max);
}

static UINT32 AkWriteBufferSize(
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

static AK_STATUS AkWriteValidateHeader(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    UINT32 slot_capacity)
{
    UINT32 header_size;

    header_size = (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE;
    if ((header == NULL) || (header->EventId == 0ull) ||
        (header->DiskHandle != disk->Handle) ||
        (header->TotalSeq == 0u) ||
        (header->Seq >= header->TotalSeq) ||
        (slot_capacity < header_size)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (header->DataLength > (slot_capacity - header_size)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((header->ByteOffsetInWrite % disk->Params.SectorSize) != 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if ((header->DataLength != 0u) &&
        ((header->DataLength % disk->Params.SectorSize) != 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    return AK_STATUS_SUCCESS;
}

static void AkWriteReleaseTargets(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* context,
    BOOLEAN include_staged)
{
    UINT32 count;

    if ((disk == NULL) || (context == NULL)) {
        return;
    }

    count = context->PostedDirectCount;
    context->PostedDirectCount = 0u;
    if (include_staged) {
        count += context->AckDirectCount;
        context->AckDirectCount = 0u;
    }
    if ((count == 0u) || (disk->Ops.release_write_targets == NULL)) {
        return;
    }
    if (!AkDiskGateEnterMustRun(disk)) {
        return;
    }
    disk->Ops.release_write_targets(disk->DiskCtx, count);
    AkDiskGateLeave(disk);
}

static void AkWriteReleaseSlotBuffer(
    AK_DISK* disk,
    void* buffer,
    UINT32 capacity)
{
    if ((buffer == NULL) ||
        (disk->Ops.release_write_slot_buffer == NULL)) {
        return;
    }
    if (!AkDiskGateEnterMustRun(disk)) {
        return;
    }
    disk->Ops.release_write_slot_buffer(disk->DiskCtx, buffer, capacity);
    AkDiskGateLeave(disk);
}

static void AkWriteBuildOp(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    AK_WRITE_OP* write_op)
{
    (void)memset(write_op, 0, sizeof(*write_op));
    write_op->DiskRuntimeId = disk->DiskRuntimeId;
    write_op->EventId = header->EventId;
    write_op->Seq = header->Seq;
    write_op->TotalSeq = header->TotalSeq;
    write_op->Lba = header->Lba;
    write_op->OffsetBytes = header->Lba * (UINT64)disk->Params.SectorSize;
    write_op->ByteOffsetInWrite = header->ByteOffsetInWrite;
    write_op->DataLength = header->DataLength;
    write_op->Flags = header->Flags;
}

static AK_STATUS AkWriteStageFragment(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    YUMEDISK_WRITE_ACK_RANGE* range)
{
    AK_WRITE_OP write_op;
    AK_STATUS status;
    BOOLEAN direct;
    void* direct_target;

    (void)memset(range, 0, sizeof(*range));
    range->EventId = header->EventId;
    range->SeqBase = header->Seq;
    range->SeqCount = 1u;

    AkWriteBuildOp(disk, header, &write_op);
    status = AK_STATUS_SUCCESS;
    direct = FALSE;
    direct_target = NULL;

    if (disk->Ops.write_target != NULL) {
        if (AkDiskGateEnter(disk)) {
            status = disk->Ops.write_target(
                disk->DiskCtx,
                &write_op,
                &direct_target);
            AkDiskGateLeave(disk);
        } else {
            status = AK_STATUS_DEVICE_NOT_READY;
        }

        if ((status == AK_STATUS_SUCCESS) && (direct_target != NULL)) {
            direct = TRUE;
        } else if (status == AK_STATUS_SUCCESS) {
            /* A success without a target is not a usable direct write; fall
               back to staging rather than losing the fragment. */
            status = AK_STATUS_NOT_SUPPORTED;
        } else if (status != AK_STATUS_NOT_SUPPORTED) {
            /* Host-side failure: this fragment fails, no fallback. */
        }
    } else {
        status = AK_STATUS_NOT_SUPPORTED;
    }

    if (!direct && (status == AK_STATUS_NOT_SUPPORTED)) {
        UINT32 capacity;
        void* buffer;

        capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE +
            header->DataLength);
        buffer = NULL;
        if (AkDiskGateEnter(disk)) {
            buffer = disk->Ops.acquire_write_slot_buffer(
                disk->DiskCtx,
                capacity);
            AkDiskGateLeave(disk);
        }
        if (buffer == NULL) {
            status = AK_STATUS_INSUFFICIENT_RESOURCES;
        } else {
            void* replacement;

            (void)memcpy(buffer, header, (size_t)capacity);
            replacement = NULL;
            if (AkDiskGateEnter(disk)) {
                status = disk->Ops.stage_write(
                    disk->DiskCtx,
                    &write_op,
                    buffer,
                    capacity,
                    (const BYTE*)buffer + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
                    header->DataLength,
                    &replacement);
                AkDiskGateLeave(disk);
            } else {
                status = AK_STATUS_DEVICE_NOT_READY;
            }

            if (status != AK_STATUS_SUCCESS) {
                AkWriteReleaseSlotBuffer(disk, buffer, capacity);
            } else {
                if (replacement != NULL) {
                    AkWriteReleaseSlotBuffer(disk, replacement, capacity);
                }
            }
        }
    }

    if (direct) {
        range->Flags = YUMEDISK_WRITE_ACK_FLAG_DIRECT;
        range->SourceVa = (UINT64)(ULONG_PTR)(
            (const BYTE*)header + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE);
        range->MediaVa = (UINT64)(ULONG_PTR)direct_target;
        range->DataLength = header->DataLength;
    }

    range->IoStatus = (LONG)status;
    return status;
}

static AK_STATUS AkWriteIssue(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* context,
    UINT32 slot_count)
{
    AK_STATUS status;
    UINT64 batch_id;
    UINT64 required;

    if ((slot_count == 0u) || (slot_count > context->SlotCount)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    required = YUMEDISK_WRITE_BATCH_SIZE(slot_count, context->SlotCapacity);
    if (required > (UINT64)context->BufferCapacity) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    batch_id = AkSessionNextTxId(disk->Session);
    context->BatchId = batch_id;
    context->PostedSlots = slot_count;

    status = AkProtocolPrepareWriteBatch(
        &context->Request,
        session_id,
        disk->Handle,
        batch_id,
        slot_count,
        context->SlotCapacity,
        context->GroupId,
        context->Acks,
        context->AckCount);
    if (status != AK_STATUS_SUCCESS) {
        context->BatchId = 0ull;
        context->PostedSlots = 0u;
        return status;
    }

    status = AkProtocolAsyncIoBegin(
        file,
        context->Request.Message,
        context->Request.Size,
        context->Buffer,
        (UINT32)required,
        &context->Async);
    if (status != AK_STATUS_SUCCESS) {
        context->BatchId = 0ull;
        context->PostedSlots = 0u;
        if ((disk->Session != NULL) &&
            AkSessionIsRunning(disk->Session) &&
            AkStatusIsRetryable(status)) {
            context->RetryTick = AkTickMs() + AK_SLOT_POLL_MS;
            return AK_STATUS_SUCCESS;
        }
        return status;
    }

    context->PostedDirectCount = context->AckDirectCount;
    context->AckDirectCount = 0u;
    context->AckCount = 0u;
    context->Active = TRUE;
    context->RetryTick = 0ull;
    AkDiskRecordWriteSlotPost(disk);
    return AK_STATUS_SUCCESS;
}

/* Turn every ack of this event already staged in this batch into a failure.
   One failed fragment fails the whole system SRB, so the earlier fragments of
   the same batch must not reach the media as successes. */
static void AkWriteFailStagedAcks(
    AK_WRITE_BATCH_CONTEXT* context,
    UINT64 event_id,
    AK_STATUS status)
{
    UINT32 index;

    for (index = 0u; index < context->AckCount; ++index) {
        YUMEDISK_WRITE_ACK_RANGE* range = &context->Acks[index];

        if ((range->EventId != event_id) ||
            (range->IoStatus != (LONG)AK_STATUS_SUCCESS)) {
            continue;
        }
        range->IoStatus = (LONG)status;
        range->Flags = 0u;
        range->SourceVa = 0ull;
        range->MediaVa = 0ull;
        range->DataLength = 0u;
    }
}

static AK_STATUS AkWriteHandleCompletion(
    AK_DISK* disk,
    HANDLE file,
    AK_WRITE_BATCH_CONTEXT* context,
    UINT32* out_filled_count,
    UINT32* out_pending_count)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    const YUMEDISK_WRITE_BATCH_RESULT* result;
    UINT32 filled_count;
    UINT32 pending_count;
    UINT32 index;

    *out_filled_count = 0u;
    *out_pending_count = 0u;
    context->Active = FALSE;
    context->BatchId = 0ull;
    context->AckCount = 0u;

    status = AkProtocolAsyncIoFinish(file, &context->Async, &bytes_transferred);
    AkWriteReleaseTargets(disk, context, FALSE);
    if (status != AK_STATUS_SUCCESS) {
        if (AkAtomicRead(&disk->StopRequested) != 0) {
            return AK_STATUS_SUCCESS;
        }
        if ((disk->Session != NULL) &&
            AkSessionIsRunning(disk->Session) &&
            AkStatusIsRetryable(status)) {
            context->RetryTick = AkTickMs() + AK_SLOT_POLL_MS;
            return AK_STATUS_SUCCESS;
        }
        return status;
    }
    (void)bytes_transferred;

    result = (const YUMEDISK_WRITE_BATCH_RESULT*)context->Buffer;
    filled_count = result->FilledCount;
    pending_count = result->PendingWriteCount;
    if (filled_count > context->PostedSlots) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        filled_count = context->PostedSlots;
    }
    if (result->AckFailureCount != 0u) {
        AkDiskRecordProtocolFailure(
            disk,
            (result->AckFailureStatus != 0)
                ? (AK_STATUS)result->AckFailureStatus
                : AK_STATUS_UNSUCCESSFUL);
    }

    /* Events the miniport finished and fully consumed: their terminal records
       can go. Confirmed EventIds never stage again. */
    if (result->ClosedCount != 0u) {
        UINT32 closed_count = result->ClosedCount;

        if (closed_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_CLOSED) {
            AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
            closed_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_CLOSED;
        }
        AkWriteEventConfirm(disk, result->ClosedEventId, closed_count);
    }

    *out_filled_count = filled_count;
    *out_pending_count = pending_count;

    if (AkProbeEnabled()) {
        UINT32 bucket;
        LONG active;

        (void)InterlockedIncrement64(&disk->WriteProbeCompletions);
        (void)InterlockedAdd64(
            &disk->WriteProbeFilled,
            (LONG64)filled_count);
        (void)InterlockedAdd64(
            &disk->WriteProbePosted,
            (LONG64)context->PostedSlots);

        bucket = (filled_count <= 1u) ? 0u
            : (filled_count < 4u) ? 1u
            : (filled_count < 8u) ? 2u : 3u;
        (void)InterlockedIncrement64(&disk->WriteProbeFilledHist[bucket]);
        bucket = (context->PostedSlots <= 1u) ? 0u
            : (context->PostedSlots < 4u) ? 1u
            : (context->PostedSlots < 8u) ? 2u : 3u;
        (void)InterlockedIncrement64(&disk->WriteProbePostedHist[bucket]);

        active = AkAtomicRead(&disk->WriteBatchActive);
        (void)InterlockedExchange64(
            &disk->WriteProbeActive,
            (LONG64)active);
        for (;;) {
            LONG64 previous;

            previous = (LONG64)AkAtomicRead64(
                &disk->WriteProbeActiveMax);
            if (previous >= (LONG64)active) {
                break;
            }
            if (InterlockedCompareExchange64(
                    (volatile LONG64*)&disk->WriteProbeActiveMax,
                    (LONG64)active,
                    previous) == previous) {
                break;
            }
        }
    }

    /* Acks the miniport says refer to gone events: the write no longer exists
       (cancelled/removed). Roll back whatever this event staged. The bitmap
       indexes the ack array this request carried, not the new slots below. */
    if (result->AckGoneBitmap != 0ull) {
        const YUMEDISK_WRITE_BATCH* sent_batch;
        const YUMEDISK_WRITE_ACK_RANGE* sent_acks;
        UINT32 sent_count;

        sent_batch = (const YUMEDISK_WRITE_BATCH*)context->Request.Message->Payload;
        sent_count = sent_batch->AckCount;
        if (sent_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS) {
            sent_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS;
        }
        sent_acks = (const YUMEDISK_WRITE_ACK_RANGE*)(sent_batch + 1);
        for (index = 0u; index < sent_count; ++index) {
            if ((result->AckGoneBitmap & (1ull << index)) != 0ull) {
                AkWriteEventFinishById(
                    disk,
                    sent_acks[index].EventId,
                    AK_STATUS_CANCELLED);
                /*
                 * The event is gone: fragments of it already staged in this
                 * batch must not be committed as successes.
                 */
                AkWriteFailStagedAcks(
                    context,
                    sent_acks[index].EventId,
                    AK_STATUS_CANCELLED);
            }
        }
    }

    for (index = 0u; index < filled_count; ++index) {
        const YUMEDISK_WRITE_SLOT_HEADER* header;
        YUMEDISK_WRITE_ACK_RANGE range;
        AK_STATUS ack_status;
        BOOLEAN protocol_error = FALSE;
        BOOLEAN event_failed = FALSE;

        header = (const YUMEDISK_WRITE_SLOT_HEADER*)(context->Buffer +
            YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
            ((UINT64)index * (UINT64)context->SlotCapacity));
        status = AkWriteValidateHeader(disk, header, context->SlotCapacity);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, status);

            /*
             * A header whose identity fields are readable still gets exactly
             * one failure ack and one terminal event; only an unreadable
             * header marks the disk broken and waits for the remove/close
             * sweep to settle the drive. TotalSeq 0 is readable but cannot
             * describe an event, so the event layer reports it once.
             */
            if ((header->EventId != 0ull) &&
                (header->DiskHandle == disk->Handle) &&
                ((header->TotalSeq == 0u) ||
                 (header->Seq < header->TotalSeq))) {
                (void)memset(&range, 0, sizeof(range));
                range.EventId = header->EventId;
                range.SeqBase = header->Seq;
                range.SeqCount = 1u;
                range.IoStatus = (LONG)AK_STATUS_INVALID_PARAMETER;
                if (context->AckCount < (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS) {
                    context->Acks[context->AckCount] = range;
                    context->AckCount += 1u;
                }
                if (header->TotalSeq == 0u) {
                    AkWriteEventRejectById(disk, header->EventId);
                } else {
                    AkWriteEventFinishById(disk,
                                           header->EventId,
                                           AK_STATUS_INVALID_PARAMETER);
                }
                AkWriteFailStagedAcks(context,
                                      header->EventId,
                                      AK_STATUS_INVALID_PARAMETER);
            } else {
                AkDiskSetBroken(disk, AK_STATUS_INVALID_PARAMETER);
            }
            continue;
        }

        if (!AkWriteEventBegin(disk,
                               header,
                               &ack_status,
                               &protocol_error,
                               &event_failed)) {
            /* Terminal/duplicate event or no tracker memory: settle the slot
               with the definite status and do not stage it. */
            if (protocol_error) {
                AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
            }
            (void)memset(&range, 0, sizeof(range));
            range.EventId = header->EventId;
            range.SeqBase = header->Seq;
            range.SeqCount = 1u;
            range.IoStatus = (LONG)ack_status;
            if (event_failed) {
                AkWriteFailStagedAcks(context, header->EventId, ack_status);
            }
        } else {
            status = AkWriteStageFragment(disk, header, &range);
            AkWriteEventEnd(disk, header, status);
            if (status != AK_STATUS_SUCCESS) {
                AkWriteFailStagedAcks(context, header->EventId, status);
            }
        }
        if (context->AckCount >= (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS) {
            AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
            return AK_STATUS_INVALID_PARAMETER;
        }
        context->Acks[context->AckCount] = range;
        context->AckCount += 1u;
        if (range.Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) {
            context->AckDirectCount += 1u;
        }
        AkDiskRecordWriteSlotCompletion(disk);
    }

    return AK_STATUS_SUCCESS;
}

static BOOLEAN AkWriteRetryReady(
    UINT64 retry_tick)
{
    return (retry_tick == 0ull) || (AkTickMs() >= retry_tick);
}

static AK_STATUS AkWriteContextInitialize(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* context,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 worker_index)
{
    AK_STATUS status;
    UINT32 capacity;

    (void)disk;
    (void)memset(context, 0, sizeof(*context));
    if ((slot_count == 0u) ||
        (slot_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
        (slot_capacity < (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    capacity = AkWriteBufferSize(slot_count, slot_capacity);
    if (capacity == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    context->Buffer = (BYTE*)AkAllocZero(capacity);
    if (context->Buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    context->BufferCapacity = capacity;
    context->SlotCount = slot_count;
    context->SlotCapacity = slot_capacity;
    context->GroupId = worker_index + 1u;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_BASE_SIZE,
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(YUMEDISK_WRITE_BATCH_MAX_ACKS),
        &context->Request);
    if (status != AK_STATUS_SUCCESS) {
        AkFree(context->Buffer);
        context->Buffer = NULL;
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&context->Async);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&context->Request);
        AkFree(context->Buffer);
        context->Buffer = NULL;
        return status;
    }
    return AK_STATUS_SUCCESS;
}

static void AkWriteContextDestroy(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* context)
{
    AkWriteReleaseTargets(disk, context, TRUE);
    AkProtocolAsyncIoDestroy(&context->Async);
    AkProtocolMessageRelease(&context->Request);
    AkFree(context->Buffer);
    context->Buffer = NULL;
}

static void AkWriteCancelContext(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* context)
{
    if (!context->Active) {
        return;
    }

    (void)AkProtocolAsyncIoCancel(file, &context->Async);
    if (context->BatchId != 0ull) {
        (void)AkProtocolCancelSlot(
            file,
            session_id,
            disk->Handle,
            YumeDiskSlotTypeWrite,
            context->BatchId);
    }
}

static DWORD WINAPI AkWriteWorkerThreadProc(
    LPVOID parameter)
{
    AK_WRITE_WORKER* worker;
    AK_DISK* disk;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;
    HANDLE start_handles[2];
    UINT32 index;

    worker = (AK_WRITE_WORKER*)parameter;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }
    disk = worker->Disk;

    start_handles[0] = disk->StartEvent;
    start_handles[1] = disk->StopEvent;
    {
        DWORD start_wait;

        start_wait = WaitForMultipleObjects(2u, start_handles, FALSE, INFINITE);
        if (start_wait == WAIT_FAILED) {
            status = AkStatusFromWin32(GetLastError());
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            AkWriteContextDestroy(disk, &worker->Batches[0]);
            AkWriteContextDestroy(disk, &worker->Batches[1]);
            return 0u;
        }
        if (start_wait == (WAIT_OBJECT_0 + 1u)) {
            AkWriteContextDestroy(disk, &worker->Batches[0]);
            AkWriteContextDestroy(disk, &worker->Batches[1]);
            return 0u;
        }
    }
    if (AkAtomicRead(&disk->StopRequested) != 0) {
        AkWriteContextDestroy(disk, &worker->Batches[0]);
        AkWriteContextDestroy(disk, &worker->Batches[1]);
        return 0u;
    }

    status = AkSessionGetTransport(disk->Session, &file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        AkWriteContextDestroy(disk, &worker->Batches[0]);
        AkWriteContextDestroy(disk, &worker->Batches[1]);
        return 0u;
    }

    worker->WaitMs = AK_SLOT_POLL_MS;
    for (;;) {
        BOOLEAN drained;

        drained = FALSE;
        if ((!worker->ShuttingDown) &&
            (AkAtomicRead(&disk->StopRequested) != 0)) {
            worker->ShuttingDown = TRUE;
        }

        if (!worker->ShuttingDown) {
            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                AK_WRITE_BATCH_CONTEXT* context;
                UINT32 slot_count;

                context = &worker->Batches[index];
                if (context->Active ||
                    !AkWriteRetryReady(context->RetryTick)) {
                    continue;
                }

                slot_count = (index == AK_WRITE_WORKER_SMALL_INDEX)
                    ? (UINT32)AkAtomicRead(&disk->WriteBatchActive)
                    : 1u;
                if (slot_count == 0u) {
                    slot_count = 1u;
                }
                if (slot_count > context->SlotCount) {
                    slot_count = context->SlotCount;
                }

                status = AkWriteIssue(
                    disk,
                    file,
                    session_id,
                    context,
                    slot_count);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    worker->ShuttingDown = TRUE;
                    break;
                }
            }
        }

        for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
            AK_WRITE_BATCH_CONTEXT* context;
            UINT32 filled_count;
            UINT32 pending_count;
            UINT32 posted_count;

            context = &worker->Batches[index];
            if (!context->Active ||
                (WaitForSingleObject(
                    context->Async.Overlapped.hEvent,
                    0u) != WAIT_OBJECT_0)) {
                continue;
            }

            posted_count = context->PostedSlots;
            filled_count = 0u;
            pending_count = 0u;
            status = AkWriteHandleCompletion(
                disk,
                file,
                context,
                &filled_count,
                &pending_count);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                worker->ShuttingDown = TRUE;
                continue;
            }

            if (filled_count == 0u) {
                /* An empty completion is the driver flushing a batch that had
                   nothing to carry; wait instead of reposting in a tight loop. */
                if (!worker->ShuttingDown &&
                    (worker->WaitMs < AK_SLOT_IDLE_POLL_MAX_MS)) {
                    worker->WaitMs *= 2u;
                    if (worker->WaitMs > AK_SLOT_IDLE_POLL_MAX_MS) {
                        worker->WaitMs = AK_SLOT_IDLE_POLL_MAX_MS;
                    }
                }
                continue;
            }

            drained = TRUE;
            worker->WaitMs = AK_SLOT_POLL_MS;
            if (filled_count < posted_count) {
                context->PartialFlushStreak += 1u;
                if (context->PartialFlushStreak >= 3u) {
                    AkDiskShrinkWriteBatchSlots(disk, filled_count);
                }
            } else {
                context->PartialFlushStreak = 0u;
                if (pending_count >= posted_count) {
                    AkDiskGrowWriteBatchSlots(
                        disk,
                        (LONG)context->SlotCount,
                        pending_count);
                }
            }
        }

        /*
         * The completion loop above can set ShuttingDown after this round's
         * issue step. Cancel must run before the wait block, otherwise a
         * posted batch nobody fills keeps the worker (and the join) blocked
         * forever. CancelIssued still sends the cancel exactly once.
         */
        if (worker->ShuttingDown && !worker->CancelIssued) {
            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                AkWriteCancelContext(
                    disk,
                    file,
                    session_id,
                    &worker->Batches[index]);
            }
            worker->CancelIssued = TRUE;
        }

        if (drained && !worker->ShuttingDown) {
            continue;
        }

        {
            HANDLE wait_handles[AK_WRITE_WORKER_BATCH_COUNT + 1u];
            UINT32 wait_count;

            wait_count = 0u;
            for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
                if (worker->Batches[index].Active) {
                    wait_handles[wait_count] =
                        worker->Batches[index].Async.Overlapped.hEvent;
                    wait_count += 1u;
                }
            }

            if (worker->ShuttingDown && (wait_count == 0u)) {
                break;
            }
            if (wait_count == 0u) {
                (void)WaitForSingleObject(disk->StopEvent, worker->WaitMs);
                continue;
            }

            if (!worker->ShuttingDown) {
                wait_handles[wait_count] = disk->StopEvent;
                wait_count += 1u;
            }
            {
                DWORD wait_status;
                DWORD wait_timeout;

                wait_timeout = worker->ShuttingDown
                    ? INFINITE
                    : worker->WaitMs;
                wait_status = WaitForMultipleObjects(
                    wait_count,
                    wait_handles,
                    FALSE,
                    wait_timeout);
                if (wait_status == WAIT_TIMEOUT) {
                    if (!worker->ShuttingDown &&
                        AkDiskTryClaimWriteFlush(disk)) {
                        status = AkProtocolFlushWriteBatches(
                            file,
                            session_id,
                            disk->Handle);
                        if ((status != AK_STATUS_SUCCESS) &&
                            (AkAtomicRead(&disk->StopRequested) == 0)) {
                            AkDiskRecordCommandFailure(disk, status);
                        }
                    }
                    if (worker->WaitMs < AK_SLOT_IDLE_POLL_MAX_MS) {
                        worker->WaitMs *= 2u;
                        if (worker->WaitMs > AK_SLOT_IDLE_POLL_MAX_MS) {
                            worker->WaitMs = AK_SLOT_IDLE_POLL_MAX_MS;
                        }
                    }
                    continue;
                }
                if (wait_status < wait_count) {
                    continue;
                }
                if (wait_status == WAIT_FAILED) {
                    status = AkStatusFromWin32(GetLastError());
                    if (!worker->ShuttingDown) {
                        AkDiskRecordCommandFailure(disk, status);
                        AkDiskSetBroken(disk, status);
                        worker->ShuttingDown = TRUE;
                    }
                }
            }
        }
    }

    AkWriteContextDestroy(disk, &worker->Batches[0]);
    AkWriteContextDestroy(disk, &worker->Batches[1]);
    return 0u;
}

AK_STATUS AkWritePlaneStart(
    AK_DISK* disk)
{
    AK_WRITE_WORKER* workers;
    UINT32 count;
    UINT32 index;
    UINT32 small_capacity;
    UINT32 large_capacity;
    UINT32 max_small_slots;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    count = disk->WriteWorkerCount;
    if (count == 0u) {
        return AK_STATUS_SUCCESS;
    }

    workers = (AK_WRITE_WORKER*)AkAllocZero(
        (size_t)count * sizeof(workers[0]));
    if (workers == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    small_capacity = (UINT32)(
        YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + AK_SMALL_WRITE_SLOT_BYTES);
    large_capacity = (UINT32)(
        YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + disk->Params.WriteSlotBytes);
    max_small_slots = (UINT32)AkAtomicRead(&disk->WriteBatchCapacity);
    if (max_small_slots == 0u) {
        max_small_slots = 1u;
    }
    if (max_small_slots > (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS) {
        max_small_slots = (UINT32)YUMEDISK_WRITE_BATCH_MAX_SLOTS;
    }

    disk->WriteWorkers = workers;
    for (index = 0u; index < count; ++index) {
        AK_STATUS status;

        workers[index].Disk = disk;
        workers[index].Index = index;
        workers[index].WaitMs = AK_SLOT_POLL_MS;
        status = AkWriteContextInitialize(
            disk,
            &workers[index].Batches[AK_WRITE_WORKER_SMALL_INDEX],
            max_small_slots,
            small_capacity,
            index);
        if (status == AK_STATUS_SUCCESS) {
            status = AkWriteContextInitialize(
                disk,
                &workers[index].Batches[AK_WRITE_WORKER_LARGE_INDEX],
                1u,
                large_capacity,
                index);
        }
        if (status != AK_STATUS_SUCCESS) {
            UINT32 cleanup;

            for (cleanup = 0u; cleanup <= index; ++cleanup) {
                AkWriteContextDestroy(disk, &workers[cleanup].Batches[0]);
                AkWriteContextDestroy(disk, &workers[cleanup].Batches[1]);
            }
            AkFree(workers);
            disk->WriteWorkers = NULL;
            disk->WriteWorkerCount = 0u;
            return status;
        }
    }

    for (index = 0u; index < count; ++index) {
        workers[index].Thread = CreateThread(
            NULL,
            0u,
            AkWriteWorkerThreadProc,
            &workers[index],
            0u,
            NULL);
        if (workers[index].Thread == NULL) {
            AkDiskSignalStop(disk);
            SetEvent(disk->StartEvent);
            AkWritePlaneJoin(disk);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return AK_STATUS_SUCCESS;
}

void AkWritePlaneJoin(
    AK_DISK* disk)
{
    AK_WRITE_WORKER* workers;
    UINT32 count;
    UINT32 index;

    if ((disk == NULL) || (disk->WriteWorkers == NULL)) {
        return;
    }

    workers = disk->WriteWorkers;
    count = disk->WriteWorkerCount;
    for (index = 0u; index < count; ++index) {
        if (workers[index].Thread != NULL) {
            (void)WaitForSingleObject(workers[index].Thread, INFINITE);
            CloseHandle(workers[index].Thread);
            workers[index].Thread = NULL;
        } else {
            AkWriteContextDestroy(disk, &workers[index].Batches[0]);
            AkWriteContextDestroy(disk, &workers[index].Batches[1]);
        }
    }

    AkFree(workers);
    disk->WriteWorkers = NULL;
    disk->WriteWorkerCount = 0u;
}
