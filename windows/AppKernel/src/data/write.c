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

/* 写批结果里的 ack 协议失败。 */
static void AkWriteApplyAckFailures(
    AK_DISK* disk,
    const YUMEDISK_WRITE_BATCH_RESULT* result)
{
    if (result->AckFailureCount != 0u) {
        AkDiskRecordProtocolFailure(
            disk,
            (result->AckFailureStatus != 0)
                ? (AK_STATUS)result->AckFailureStatus
                : AK_STATUS_UNSUCCESSFUL);
    }
}

/* 写批结果里的写事件终态，是 staging 提交/回滚的唯一来源：每条在锁外收口
   一次，Status 为 0 提交，非 0 回滚整笔 staging。 */
static void AkWriteApplyClosed(
    AK_DISK* disk,
    const YUMEDISK_WRITE_BATCH_RESULT* result)
{
    UINT32 closed_count = result->ClosedCount;
    UINT32 index;

    if (closed_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_CLOSED) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        closed_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_CLOSED;
    }
    for (index = 0u; index < closed_count; ++index) {
        AkWriteEventClosed(
            disk,
            result->Closed[index].EventId,
            result->Closed[index].Status);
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
        /* 完成失败不再重投：这一批带出去的 ack 已经结算，重投只会带新组装的
           ack，旧 ack 永久丢失，对应写事件等不到这些 seq。结算后的失败只出现
           在拆除过程中，宿主不重发 ack、不读结果。 */
        if (AkAtomicRead(&disk->StopRequested) != 0) {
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
        AkWriteApplyAckFailures(disk, result);
    }

    /* 驱动给出的写事件终态，是 staging 提交/回滚的唯一来源。 */
    if (result->ClosedCount != 0u) {
        AkWriteApplyClosed(disk, result);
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

    /* AckGoneBitmap 只是驱动告诉宿主“这条 ack 对应的事件已经不在了”。
       写事件的 staging 只按 closed 收口，gone ack 不再单独回滚：事件要么已经
       被 closed 收口，要么由移除/关闭统一丢弃。 */

    for (index = 0u; index < filled_count; ++index) {
        const YUMEDISK_WRITE_SLOT_HEADER* header;
        YUMEDISK_WRITE_ACK_RANGE range;
        AK_STATUS ack_status;

        header = (const YUMEDISK_WRITE_SLOT_HEADER*)(context->Buffer +
            YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
            ((UINT64)index * (UINT64)context->SlotCapacity));
        status = AkWriteValidateHeader(disk, header, context->SlotCapacity);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, status);

            /*
             * 槽头能归属到单笔事件时回一条失败 ack；事件不在这里合成终态，
             * 它由驱动按失败 SRB 的 closed 收口。只有 EventId 为 0 或盘句柄
             * 不匹配这类无法归属的槽头才把盘置 Broken。
             */
            if ((header->EventId != 0ull) &&
                (header->DiskHandle == disk->Handle)) {
                (void)memset(&range, 0, sizeof(range));
                range.EventId = header->EventId;
                range.SeqBase = header->Seq;
                range.SeqCount = 1u;
                range.IoStatus = (LONG)AK_STATUS_INVALID_PARAMETER;
                /* 该事件已经确定失败：后续分片不再 stage，等驱动的 closed。 */
                AkWriteEventEnd(disk, header, AK_STATUS_INVALID_PARAMETER);
            } else {
                AkDiskSetBroken(disk, AK_STATUS_INVALID_PARAMETER);
                continue;
            }
        } else if (!AkWriteEventBegin(disk, header, &ack_status)) {
            /* 事件已经失败或没有记录内存：只回失败 ack，不 stage。 */
            (void)memset(&range, 0, sizeof(range));
            range.EventId = header->EventId;
            range.SeqBase = header->Seq;
            range.SeqCount = 1u;
            range.IoStatus = (LONG)ack_status;
        } else {
            status = AkWriteStageFragment(disk, header, &range);
            AkWriteEventEnd(disk, header, status);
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

/* 完成一轮批结果处理之后应答顺序栅栏。代次只增不减，worker 按自己本轮开始时
   看到的代次应答；事件线程在代次之后要求的那一轮会重新处理一遍结果。 */
static void AkWriteWorkerAckDrain(
    AK_DISK* disk,
    AK_WRITE_WORKER* worker,
    LONG generation)
{
    if (worker->DrainAckedGeneration >= generation) {
        return;
    }
    worker->DrainAckedGeneration = generation;
    SetEvent(disk->WriteDrainDone);
}

/*
 * StopRequest 到上层之前的顺序前提：驱动把该单元所有 close 确认项送进结果
 * 缓冲之后才投 StopRequest，宿主必须先把这些已经完成的批结果处理完（含
 * closed 的提交/回滚），上层接管 staging 才不会带走已失败事件的数据。
 *
 * 推进方是各写 worker：事件线程只发一个代次并等它们在一轮结果处理之后应答。
 * 不新增线程、不重试、不加超时。
 */
void
AkDiskWritePlaneDrainCompleted(
    AK_DISK* disk)
{
    UINT32 index;
    LONG generation;

    if ((disk == NULL) || disk->PageDelivery ||
        (disk->WriteWorkers == NULL) || (disk->WriteWorkerCount == 0u) ||
        (disk->WriteDrainEvent == NULL) || (disk->WriteDrainDone == NULL) ||
        (AkAtomicRead(&disk->WritePlaneJoined) != 0)) {
        return;
    }
    /* 拆除已经开门：staging 由 DeviceRemoved/close 统一丢弃，不再等结果。 */
    if (AkAtomicRead(&disk->StopRequested) != 0) {
        return;
    }

    ResetEvent(disk->WriteDrainDone);
    generation = InterlockedIncrement(&disk->WriteDrainGeneration);
    SetEvent(disk->WriteDrainEvent);

    for (;;) {
        BOOLEAN all_processed = TRUE;

        /* 先清提示再检查：worker 先写代次再置事件，提示丢一次不会丢代次。 */
        ResetEvent(disk->WriteDrainDone);
        if ((AkAtomicRead(&disk->WritePlaneJoined) != 0) ||
            (AkAtomicRead(&disk->StopRequested) != 0)) {
            break;
        }
        for (index = 0u; index < disk->WriteWorkerCount; ++index) {
            AK_WRITE_WORKER* worker = &disk->WriteWorkers[index];

            if ((worker->Thread != NULL) &&
                (AkAtomicRead(&worker->DrainAckedGeneration) < generation)) {
                all_processed = FALSE;
                break;
            }
        }
        if (all_processed) {
            break;
        }
        (void)WaitForSingleObject(disk->WriteDrainDone, INFINITE);
    }

    ResetEvent(disk->WriteDrainEvent);
}

/*
 * 空闲零槽 flush。零槽请求自己的结果缓冲也会携带 Closed[]（驱动把确认项填进
 * 每个完成的结果），所以这里必须像普通批完成一样处理终态，不能只看返回状态。
 *
 * 输出长度按 `YUMEDISK_WRITE_BATCH_SIZE(0, 0)` 给：KMDF 按输出容量校验至少
 * 是一个结果头，只给请求正文大小时零槽冲刷会被 `STATUS_BUFFER_TOO_SMALL`
 * 拒绝，半满批连同它的系统 WRITE SRB 会留在驱动里没人收。
 */
static AK_STATUS AkWriteFlushIdle(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id)
{
    AK_MESSAGE_BUFFER buffer;
    AK_STATUS status;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandWriteBatch,
        (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(0u),
        (ULONG)YUMEDISK_WRITE_BATCH_SIZE(0u, 0u),
        &buffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolPrepareWriteBatch(
        &buffer,
        session_id,
        disk->Handle,
        0ull,
        0u,
        0u,
        0u,
        NULL,
        0u);
    if (status == AK_STATUS_SUCCESS) {
        status = AkProtocolSendMessage(file, &buffer, NULL);
    }
    if (status == AK_STATUS_SUCCESS) {
        const YUMEDISK_WRITE_BATCH_RESULT* result =
            (const YUMEDISK_WRITE_BATCH_RESULT*)buffer.Message;

        AkWriteApplyAckFailures(disk, result);
        AkWriteApplyClosed(disk, result);
    }

    AkProtocolMessageRelease(&buffer);
    return status;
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
        LONG pass_generation;

        drained = FALSE;
        pass_generation = AkAtomicRead(&disk->WriteDrainGeneration);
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
         * 这一轮的结果已经处理完，应答 StopRequest 的顺序栅栏。应答按本轮
         * 开始时看到的代次计：事件线程在代次之后才要求的那一轮会再走一遍
         * 结果处理，所以 closed 不会漏。
         */
        AkWriteWorkerAckDrain(disk, worker, pass_generation);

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
            HANDLE wait_handles[AK_WRITE_WORKER_BATCH_COUNT + 2u];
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
                HANDLE idle_handles[2];
                UINT32 idle_count = 0u;

                idle_handles[idle_count++] = disk->StopEvent;
                if (disk->WriteDrainEvent != NULL) {
                    idle_handles[idle_count++] = disk->WriteDrainEvent;
                }
                (void)WaitForMultipleObjects(idle_count,
                                             idle_handles,
                                             FALSE,
                                             worker->WaitMs);
                continue;
            }

            if (!worker->ShuttingDown) {
                wait_handles[wait_count] = disk->StopEvent;
                wait_count += 1u;
                if (disk->WriteDrainEvent != NULL) {
                    wait_handles[wait_count] = disk->WriteDrainEvent;
                    wait_count += 1u;
                }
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
                        status = AkWriteFlushIdle(
                            disk,
                            file,
                            session_id);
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
    LONG generation;

    if ((disk == NULL) || (disk->WriteWorkers == NULL) ||
        (AkAtomicRead(&disk->WritePlaneJoined) != 0)) {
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

    /*
     * 线程已经退出，不会再应答结果栅栏：把当前代次直接应答，解除可能在等的
     * 会话事件线程。数组保留到 AkDiskDestroy，并发读者不会踩到已释放内存。
     */
    generation = AkAtomicRead(&disk->WriteDrainGeneration);
    for (index = 0u; index < count; ++index) {
        workers[index].DrainAckedGeneration = generation;
    }
    if (disk->WriteDrainDone != NULL) {
        SetEvent(disk->WriteDrainDone);
    }
    AkAtomicSet(&disk->WritePlaneJoined, 1);
}
