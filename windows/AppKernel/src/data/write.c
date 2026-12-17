#include "data/write.h"

#include "data/tuning.h"
#include "data/write_event.h"

static AK_STATUS AkWriteValidateHeader(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    UINT32 slot_capacity)
{
    const UINT32 header_size = (UINT32)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE;
    if ((header == NULL) || (header->EventId == 0ull) ||
        (header->DiskHandle != disk->Handle) ||
        (header->TotalSeq == 0u) ||
        (header->Seq >= header->TotalSeq) ||
        (slot_capacity < header_size)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (header->Reserved0 || header->Reserved1 || header->Flags ||
        !header->DataLength || header->DataLength > slot_capacity - header_size ||
        !AkBatchRangeValid(&disk->Params, header->Lba, header->DataLength, header->ByteOffsetInWrite)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    return AK_STATUS_SUCCESS;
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
    AkDiskGateEnterMustRun(disk);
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

static AK_STATUS AkWriteStageCopy(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    const AK_WRITE_OP* op)
{
    UINT32 capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + header->DataLength);
    void* buffer = NULL;
    void* replacement = NULL;
    AK_STATUS status;

    if (AkDiskGateEnter(disk)) {
        buffer = disk->Ops.acquire_write_slot_buffer(disk->DiskCtx, capacity);
        AkDiskGateLeave(disk);
    }
    if (buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    (void)memcpy(buffer, header, capacity);
    if (AkDiskGateEnter(disk)) {
        status = disk->Ops.stage_write(
            disk->DiskCtx, op, buffer, capacity,
            (const BYTE*)buffer + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
            header->DataLength, &replacement);
        AkDiskGateLeave(disk);
    } else {
        status = AK_STATUS_DEVICE_NOT_READY;
    }

    /* 暂存成功后原缓冲归宿主，宿主可以交回一个替换缓冲。 */
    AkWriteReleaseSlotBuffer(disk, (status == AK_STATUS_SUCCESS) ? replacement : buffer, capacity);
    return status;
}

static AK_STATUS AkWriteStageFragment(
    AK_DISK* disk,
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    YUMEDISK_WRITE_ACK_RANGE* range)
{
    AK_WRITE_OP write_op;
    AK_STATUS status;
    void* direct_target = NULL;

    AkWriteBuildOp(disk, header, &write_op);
    if (disk->Ops.write_target == NULL) {
        return AkWriteStageCopy(disk, header, &write_op);
    }
    if (!AkDiskGateEnter(disk)) {
        return AK_STATUS_DEVICE_NOT_READY;
    }
    status = disk->Ops.write_target(disk->DiskCtx, &write_op, &direct_target);
    AkDiskGateLeave(disk);
    if ((status == AK_STATUS_NOT_SUPPORTED) ||
        ((status == AK_STATUS_SUCCESS) && (direct_target == NULL))) {
        return AkWriteStageCopy(disk, header, &write_op);
    }
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    range->Flags = YUMEDISK_WRITE_ACK_FLAG_DIRECT;
    range->SourceVa = (UINT64)(ULONG_PTR)(
        (const BYTE*)header + YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE);
    range->MediaVa = (UINT64)(ULONG_PTR)direct_target;
    range->DataLength = header->DataLength;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkWriteIssue(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id,
    AK_BATCH_CONTEXT* context,
    UINT32 slot_count)
{
    AK_STATUS status;
    UINT64 required;

    if ((slot_count == 0u) || (slot_count > context->MaxSlotCount)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    required = YUMEDISK_WRITE_BATCH_SIZE(slot_count, context->SlotStride);
    if (required > (UINT64)context->BufferCapacity) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkProtocolPrepareWriteBatch(
        &context->Request,
        session_id,
        disk->Handle,
        AkSessionNextTxId(disk->Session),
        slot_count,
        context->SlotStride,
        context->GroupId,
        context->AckCount);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkBatchSubmit(context, file, disk->Session, (DWORD)required);
    if (status == AK_STATUS_SUCCESS && context->Async.Active) {
        (void)InterlockedIncrement64(&disk->Stats.WriteSlotPosts);
    }
    return status;
}

/* ACK 完成码只用于记录协议错误，Closed[].Status 才决定暂存数据的提交或回滚。 */
static void AkWriteApplyAckStatus(
    AK_DISK* disk,
    const YUMEDISK_WRITE_BATCH_RESULT* result,
    UINT32 ack_count)
{
    UINT32 index;

    for (index = 0u; index < ack_count; ++index) {
        if (YUMEDISK_WRITE_ACK_STATUS_GET(result, index) !=
            YUMEDISK_WRITE_ACK_STATUS_INVALID) {
            continue;
        }
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
    }
}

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

_Static_assert(YUMEDISK_WRITE_BATCH_MAX_SLOTS <= YUMEDISK_WRITE_BATCH_MAX_ACKS,
               "Each write slot needs an ACK");

static UINT32 AkWriteProcessSlots(
    AK_DISK* disk,
    AK_BATCH_CONTEXT* context,
    UINT32 filled_count)
{
    YUMEDISK_WRITE_ACK_RANGE* acks = AkProtocolWriteAcks(&context->Request);
    UINT32 count = 0u;
    UINT32 index;

    (void)memset(acks, 0, (size_t)filled_count * sizeof(*acks));
    for (index = 0u; index < filled_count; ++index) {
        const YUMEDISK_WRITE_SLOT_HEADER* header =
            (const YUMEDISK_WRITE_SLOT_HEADER*)(context->Buffer +
                YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE + ((size_t)index * context->SlotStride));
        YUMEDISK_WRITE_ACK_RANGE* range = &acks[count];
        AK_STATUS status = AkWriteValidateHeader(disk, header, context->SlotStride);

        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, status);
            /* 无法定位写事件时不能构造 ACK。其余无效槽只让所属事件失败。 */
            if ((header->EventId == 0ull) || (header->DiskHandle != disk->Handle)) {
                AkDiskSetBroken(disk, AK_STATUS_INVALID_PARAMETER);
                continue;
            }
            AkWriteEventReject(disk, header->EventId, status);
        } else {
            AK_WRITE_EVENT* event;
            status = AkWriteEventBegin(disk, header->EventId, &event);
            if (status == AK_STATUS_SUCCESS) {
                status = AkWriteStageFragment(disk, header, range);
                AkWriteEventEnd(disk, event, status);
            }
        }

        range->EventId = header->EventId;
        range->SeqBase = header->Seq;
        range->SeqCount = 1u;
        range->IoStatus = status;
        ++count;
        if (range->Flags & YUMEDISK_WRITE_ACK_FLAG_DIRECT) {
            context->DirectLeaseCount += 1u;
        }
        (void)InterlockedIncrement64(&disk->Stats.WriteSlotCompletions);
    }
    return count;
}

static AK_STATUS AkWriteHandleCompletion(
    AK_DISK* disk,
    HANDLE file,
    AK_BATCH_CONTEXT* context,
    UINT32* out_filled_count)
{
    AK_STATUS status;
    const YUMEDISK_WRITE_BATCH_RESULT* result;
    UINT32 filled_count;
    UINT32 ack_count;
    const YUMEDISK_WRITE_BATCH* posted = (const YUMEDISK_WRITE_BATCH*)context->Request.Message->Payload;

    if (out_filled_count != NULL) *out_filled_count = 0u;
    status = AkBatchFinish(disk, context, file);
    /* 同一上下文先归还已完成批的 DIRECT 目标，再收集下一批；重投期间不归还。 */
    AkBatchReleaseLeases(disk, context, disk->Ops.release_write_targets);
    if (status != AK_STATUS_SUCCESS) {
        /* 完成失败不读结果、不重投 ACK。只有非拆除路径报告错误。 */
        return AkAtomicRead(&disk->StopRequested) ? AK_STATUS_SUCCESS : status;
    }
    result = (const YUMEDISK_WRITE_BATCH_RESULT*)context->Buffer;
    filled_count = result->FilledCount;
    if (filled_count > posted->SlotCount) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        filled_count = posted->SlotCount;
    }

    ack_count = posted->AckCount;
    if (ack_count > (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_INVALID_PARAMETER);
        ack_count = (UINT32)YUMEDISK_WRITE_BATCH_MAX_ACKS;
    }

    if (AkProbeEnabled()) {
        AkWriteRecordBatchProbe(disk, posted->SlotCount, filled_count);
    }

    /* 本批分片的 ACK 随下一批提交。Closed 只包含已经结算的事件。 */
    context->AckCount = AkWriteProcessSlots(disk, context, filled_count);
    AkWriteApplyClosed(disk, result);
    AkWriteApplyAckStatus(disk, result, ack_count);

    /* 停止时只结算在途批，不再为下一轮调节槽数。 */
    if (out_filled_count != NULL && filled_count != 0u) {
        UINT32 pending = result->PendingWriteCount;
        AK_BATCH_ADJUSTMENT adjustment = AkBatchRecordFill(
            posted->SlotCount, filled_count, pending, FALSE, &context->PartialFlushStreak);
        AkTuneWriteBatch(disk, adjustment, context->MaxSlotCount, filled_count, pending);
        *out_filled_count = filled_count;
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkWriteContextInitialize(AK_BATCH_CONTEXT* batch, UINT32 worker_index,
    UINT32 slots, UINT32 payload_bytes)
{
    UINT64 stride = (UINT64)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + payload_bytes;
    return AkBatchInitialize(batch, worker_index, slots, stride,
        YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE, (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(slots));
}

static void AkWriteDestroyWorkerBatches(AK_DISK* disk, AK_WRITE_WORKER* worker)
{
    UINT32 index;

    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        AK_BATCH_CONTEXT* batch = &worker->Batches[index];
        AkBatchReleaseLeases(disk, batch, disk->Ops.release_write_targets);
        AkBatchDestroy(batch);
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
    AkAtomicSet(&worker->DrainAckedGeneration, generation);
    SetEvent(disk->WriteDrainDone);
}

/* 每个写 worker 在新代次下检查两份异步批后应答。若正在同步零槽冲刷，
   先应用返回的 Closed，再进入下一轮。移除时 StopEvent 可中断等待。 */
BOOLEAN
AkDiskWritePlaneDrainCompleted(AK_DISK* disk, UINT64 deadline)
{
    UINT32 index;
    LONG generation;
    BOOLEAN drained = FALSE;

    /* Published slot disks own the array through final release. StopEvent also
       wakes a waiter that was already inside the drain loop at removal. */
    if (AkAtomicRead(&disk->StopRequested)) return FALSE;
    if (disk->Params.PageDelivery) return TRUE;

    generation = InterlockedIncrement(&disk->WriteDrainGeneration);
    SetEvent(disk->WriteDrainEvent);

    for (;;) {
        BOOLEAN all_processed = TRUE;

        /* 先清提示再检查：worker 先写代次再置事件，提示丢一次不会丢代次。 */
        ResetEvent(disk->WriteDrainDone);
        if (AkAtomicRead(&disk->StopRequested) != 0) {
            break;
        }
        for (index = 0u; index < disk->Params.WriteWorkerCount; ++index) {
            AK_WRITE_WORKER* worker = &disk->WriteWorkers[index];

            if ((AkAtomicRead(&worker->Finished) == 0) &&
                (AkAtomicRead(&worker->DrainAckedGeneration) < generation)) {
                all_processed = FALSE;
                break;
            }
        }
        if (all_processed) {
            drained = TRUE;
            break;
        }
        {
            HANDLE handles[] = {disk->WriteDrainDone, disk->StopEvent};
            DWORD remaining = AkStopRemainingMs(deadline);
            if (!remaining) break;
            DWORD wait = WaitForMultipleObjects(2u, handles, FALSE, remaining);
            /* 睡眠后按原截止时间复核，只有停止或等待失败才提前退出。 */
            if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) break;
        }
    }

    ResetEvent(disk->WriteDrainEvent);
    return drained;
}

static AK_STATUS AkWriteFlushIdle(AK_DISK* disk, HANDLE file, UINT64 session_id)
{
    AK_WRITE_FLUSH flush = {0};
    AK_STATUS status = AkProtocolFlushWriteBatches(file, session_id, disk->Handle, &flush);
    if (status == AK_STATUS_SUCCESS) {
        /* 零槽冲刷不带 ACK，仍可能返回其他写事件的终态。 */
        AkWriteApplyClosed(disk, &flush.Result);
    }
    return status;
}

static void AkWriteFinishBatches(AK_WRITE_WORKER* worker, HANDLE file)
{
    AK_DISK* disk = worker->Disk;
    UINT32 index;

    /* Withdraw both queues before waiting on either. A successful completion
       still owns its Closed records and ACK results, even during stop. */
    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        AK_BATCH_CONTEXT* batch = &worker->Batches[index];
        AkProtocolCancelBatch(file, &batch->Async, &batch->Request);
    }
    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        AK_BATCH_CONTEXT* batch = &worker->Batches[index];
        if (batch->Async.Active) {
            AK_STATUS status = AkWriteHandleCompletion(disk, file, batch, NULL);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
            }
        }
    }
}

/* 大小两批都尝试投递后再扫描完成，避免立即完成的小批阻塞大批。 */
static AK_STATUS AkWriteIssueReady(AK_WRITE_WORKER* worker, HANDLE file, UINT64 session_id)
{
    AK_DISK* disk = worker->Disk;
    UINT32 index;

    for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
        AK_BATCH_CONTEXT* context = &worker->Batches[index];
        UINT32 slots;
        AK_STATUS status;
        if (context->Async.Active || !AkRetryReady(context->RetryTick)) {
            continue;
        }
        slots = (index == AK_WRITE_WORKER_SMALL_INDEX)
            ? (UINT32)AkAtomicRead(&disk->WriteBatch.Active) : 1u;
        slots = AkBatchSlotCount(slots, context->MaxSlotCount);
        status = AkWriteIssue(disk, file, session_id, context, slots);
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }
    }
    return AK_STATUS_SUCCESS;
}

static DWORD WINAPI AkWriteWorkerThreadProc(
    LPVOID parameter)
{
    AK_WRITE_WORKER* worker = (AK_WRITE_WORKER*)parameter;
    AK_DISK* disk = worker->Disk;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;
    DWORD wait_ms = AK_SLOT_POLL_MS;
    UINT32 index;

    if (!AkDiskWaitForWorkerStart(disk, &file, &session_id)) {
        goto cleanup;
    }

    while (AkAtomicRead(&disk->StopRequested) == 0) {
        BOOLEAN repost_now = FALSE;
        LONG pass_generation = AkAtomicRead(&disk->WriteDrainGeneration);
        HANDLE handles[AK_WRITE_WORKER_BATCH_COUNT + 2u];
        UINT32 count = 0u;
        DWORD wait;

        status = AkWriteIssueReady(worker, file, session_id);
        if (status != AK_STATUS_SUCCESS) {
            goto failed;
        }

        for (index = 0u; index < AK_WRITE_WORKER_BATCH_COUNT; ++index) {
            AK_BATCH_CONTEXT* context = &worker->Batches[index];
            UINT32 filled_count;
            if (!context->Async.Active) {
                continue;
            }
            wait = WaitForSingleObject(context->Async.Overlapped.hEvent, 0u);
            if (wait == WAIT_FAILED) {
                status = AkStatusFromWin32(GetLastError());
                goto failed;
            }
            if (wait == WAIT_TIMEOUT) {
                handles[count++] = context->Async.Overlapped.hEvent;
                continue;
            }
            status = AkWriteHandleCompletion(disk, file, context, &filled_count);
            if (status != AK_STATUS_SUCCESS) {
                goto failed;
            }
            if (filled_count == 0u) {
                wait_ms = AkBackoffWait(wait_ms);
                continue;
            }

            repost_now = TRUE;
            wait_ms = AK_SLOT_POLL_MS;
        }

        AkWriteWorkerAckDrain(disk, worker, pass_generation);

        if (repost_now) {
            continue;
        }
        handles[count] = disk->StopEvent;
        handles[count + 1u] = disk->WriteDrainEvent;
        wait = WaitForMultipleObjects(count + 2u, handles, FALSE, wait_ms);
        if (wait == WAIT_FAILED) {
            status = AkStatusFromWin32(GetLastError());
            goto failed;
        }
        /* 有在途批时，由一个 worker 发零槽冲刷。 */
        if (wait == WAIT_TIMEOUT && count != 0u) {
            if (AkBatchTryClaimFlush(&disk->WriteBatch)) {
                status = AkWriteFlushIdle(disk, file, session_id);
                if ((status != AK_STATUS_SUCCESS) && (AkAtomicRead(&disk->StopRequested) == 0)) {
                    AkDiskRecordCommandFailure(disk, status);
                }
            }
            wait_ms = AkBackoffWait(wait_ms);
        }
    }
    goto finish;

failed:
    AkDiskRecordCommandFailure(disk, status);
    AkDiskSetBroken(disk, status);
finish:
    AkWriteFinishBatches(worker, file);
cleanup:
    AkWriteDestroyWorkerBatches(disk, worker);
    AkAtomicSet(&worker->Finished, 1);
    SetEvent(disk->WriteDrainDone);
    return 0u;
}

AK_STATUS AkWritePlaneStart(
    AK_DISK* disk)
{
    AK_WRITE_WORKER* workers;
    UINT32 count = disk->Params.WriteWorkerCount;
    UINT32 max_small_slots = AkBatchCapacity(disk->Params.QueueDepth, count, YUMEDISK_WRITE_BATCH_MAX_SLOTS);
    UINT32 index;

    disk->WriteBatch.Active = (LONG)AkBatchSlotCount(AK_INITIAL_BATCH_ACTIVE_SLOTS, max_small_slots);
    workers = (AK_WRITE_WORKER*)AkAllocZero((size_t)count * sizeof(*workers));
    if (workers == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Disk rollback joins started threads and destroys every unclaimed batch. */
    disk->WriteWorkers = workers;
    for (index = 0u; index < count; ++index) {
        AK_STATUS status;

        workers[index].Disk = disk;
        status = AkWriteContextInitialize(&workers[index].Batches[AK_WRITE_WORKER_SMALL_INDEX],
            index, max_small_slots, AK_SMALL_WRITE_SLOT_BYTES);
        if (status == AK_STATUS_SUCCESS) {
            status = AkWriteContextInitialize(&workers[index].Batches[AK_WRITE_WORKER_LARGE_INDEX],
                index, 1u, disk->Params.WriteSlotBytes);
        }
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }
    }

    for (index = 0u; index < count; ++index) {
        workers[index].Thread = AkStartThread(AkWriteWorkerThreadProc, &workers[index]);
        if (workers[index].Thread == NULL) {
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return AK_STATUS_SUCCESS;
}

void AkWritePlaneJoin(AK_DISK* disk)
{
    UINT32 index;

    for (index = 0u; index < disk->Params.WriteWorkerCount; ++index) {
        AK_WRITE_WORKER* worker = &disk->WriteWorkers[index];
        if (worker->Thread != NULL) {
            AkJoinThread(&worker->Thread);
        } else {
            AkWriteDestroyWorkerBatches(disk, worker);
        }
    }
}
