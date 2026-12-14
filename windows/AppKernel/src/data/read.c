#include "data/read.h"

#include "data/tuning.h"

static UINT32 AkReadEventBase(UINT32 slot_count)
{
    return (UINT32)(
        YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        ((UINT64)slot_count * (UINT64)sizeof(YUMEDISK_READ_SLOT_EVENT)));
}

static AK_STATUS AkReadBufferSize(
    UINT32 slot_count,
    UINT32 stride,
    UINT32* out_size)
{
    UINT64 size;

    if ((out_size == NULL) || (slot_count == 0u) ||
        (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    size = (UINT64)AkReadEventBase(slot_count) +
        ((UINT64)slot_count * (UINT64)stride);
    if (size > (UINT64)MAXDWORD) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_size = (UINT32)size;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkReadEnsureStride(
    AK_READ_BATCH_CONTEXT* context,
    UINT32 required_stride)
{
    AK_STATUS status;
    BYTE* buffer;
    UINT32 capacity;

    if (required_stride <= context->PayloadStride) {
        return AK_STATUS_SUCCESS;
    }

    status = AkReadBufferSize(context->SlotCapacity, required_stride, &capacity);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    buffer = (BYTE*)AkAllocZero(capacity);
    if (buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AkFree(context->Buffer);
    context->Buffer = buffer;
    context->BufferCapacity = capacity;
    context->PayloadStride = required_stride;
    return AK_STATUS_SUCCESS;
}

static void AkReadBuildOp(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record,
    AK_READ_OP* read_op)
{
    (void)memset(read_op, 0, sizeof(*read_op));
    read_op->DiskRuntimeId = disk->DiskRuntimeId;
    read_op->EventId = event_record->EventId;
    read_op->Lba = event_record->Lba;
    read_op->OffsetBytes = event_record->Lba * (UINT64)disk->Params.SectorSize;
    read_op->BlockCount = event_record->BlockCount;
    read_op->DataLength = event_record->DataLength;
    read_op->Flags = 0u;
}

static AK_STATUS AkReadValidateEvent(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record)
{
    UINT64 bytes_from_blocks;
    UINT64 offset;

    if ((event_record->EventId == 0ull) ||
        (event_record->DiskHandle != disk->Handle)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    if ((event_record->DataLength != 0u) &&
        ((event_record->DataLength % disk->Params.SectorSize) != 0u)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    /* BlockCount == 0 只允许 DataLength == 0；其余必须覆盖同一段字节。 */
    bytes_from_blocks =
        (UINT64)event_record->BlockCount * (UINT64)disk->Params.SectorSize;
    if (bytes_from_blocks != (UINT64)event_record->DataLength) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    /* 用除法判 Lba 上界，避免乘出 64 位回绕。 */
    if (event_record->Lba >
        (disk->Params.DiskSizeBytes / (UINT64)disk->Params.SectorSize)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    offset = event_record->Lba * (UINT64)disk->Params.SectorSize;
    if ((UINT64)event_record->DataLength >
        (disk->Params.DiskSizeBytes - offset)) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    return AK_STATUS_SUCCESS;
}

static void AkReadReleaseLeases(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* context)
{
    UINT32 count;

    count = context->DirectAckCount;
    context->DirectAckCount = 0u;
    if ((count == 0u) || (disk->Ops.release_read_sources == NULL)) {
        return;
    }
    if (!AkDiskGateEnterMustRun(disk)) {
        return;
    }
    disk->Ops.release_read_sources(disk->DiskCtx, count);
    AkDiskGateLeave(disk);
}

static AK_STATUS AkReadIssue(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id,
    AK_READ_BATCH_CONTEXT* context,
    const YUMEDISK_READ_BATCH_ACK* acks,
    UINT32 ack_count)
{
    AK_STATUS status;
    UINT64 batch_id;
    UINT32 slot_count;
    UINT32 index;
    UINT64 output_need;
    UINT32 output_size;
    PYUMEDISK_READ_BATCH_RESULT result;

    if (ack_count > (UINT32)YUMEDISK_READ_BATCH_MAX_ACKS) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    slot_count = (UINT32)AkAtomicRead(&disk->ReadBatchActive);
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > context->SlotCapacity) {
        slot_count = context->SlotCapacity;
    }

    batch_id = AkSessionNextTxId(disk->Session);
    status = AkProtocolPrepareReadBatch(
        &context->Request,
        session_id,
        disk->Handle,
        batch_id,
        acks,
        ack_count,
        slot_count,
        context->GroupId);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    result = (PYUMEDISK_READ_BATCH_RESULT)context->Buffer;
    result->EventCount = 0u;
    result->AckFailureCount = 0u;
    result->AckFailureStatus = 0;
    result->PendingReadCount = 0u;

    /* 只把本次实际要用的槽数交给驱动：缓冲区仍按最大槽数分配（事件区基址
       固定在最大槽数之后），但输出长度按当前活跃槽数收缩。否则 Q1 的每一
       次 4K 读都要让驱动处理一遍最大槽数的 result 区，读延迟被抬高数倍。
       收缩按当前活跃槽数计算，但带 ack 的投递必须覆盖这些 ack 的载荷区间：
       ReadBatchActive 是多个读 worker 共享的，收缩后上一批的 ack 仍按旧布局
       记 PayloadOffset，输出长度比它小会让驱动判越界、把这些读判失败。 */
    output_need = (UINT64)AkReadEventBase(context->SlotCapacity) +
                  ((UINT64)slot_count * (UINT64)context->PayloadStride);
    for (index = 0u; index < ack_count; ++index) {
        UINT64 ack_end;

        if ((acks[index].PayloadVa != 0u) || (acks[index].DataLength == 0u)) {
            continue;
        }
        ack_end = (UINT64)acks[index].PayloadOffset +
                  (UINT64)acks[index].DataLength;
        if (ack_end > output_need) {
            output_need = ack_end;
        }
    }
    if (output_need > context->BufferCapacity) {
        output_need = context->BufferCapacity;
    }
    output_size = (UINT32)output_need;

    status = AkProtocolAsyncIoBegin(
        file,
        context->Request.Message,
        context->Request.Size,
        context->Buffer,
        output_size,
        &context->Async);
    if (status != AK_STATUS_SUCCESS) {
        if ((disk->Session != NULL) &&
            AkSessionIsRunning(disk->Session) &&
            AkStatusIsRetryable(status)) {
            context->RetryTick = AkTickMs() + AK_SLOT_POLL_MS;
            return AK_STATUS_SUCCESS;
        }
        return status;
    }

    AkReadReleaseLeases(disk, context);
    AkDiskRecordReadSlotPost(disk);
    context->BatchId = batch_id;
    context->InflightSlots = slot_count;
    context->Active = TRUE;
    context->RetryTick = 0ull;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkReadHandleCompletion(
    AK_DISK* disk,
    HANDLE file,
    AK_READ_BATCH_CONTEXT* context,
    UINT32* out_ack_count,
    UINT32* out_event_count,
    UINT32* out_pending_count,
    BOOLEAN* out_idle)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    PYUMEDISK_READ_BATCH_RESULT result;
    YUMEDISK_READ_SLOT_EVENT events[YUMEDISK_READ_BATCH_MAX_SLOTS];
    AK_STATUS event_statuses[YUMEDISK_READ_BATCH_MAX_SLOTS];
    UINT32 slot_count;
    UINT32 event_count;
    UINT32 max_length;
    UINT32 index;
    BYTE* payload_base;

    *out_ack_count = 0u;
    *out_event_count = 0u;
    *out_pending_count = 0u;
    *out_idle = FALSE;

    context->Active = FALSE;
    context->BatchId = 0ull;

    status = AkProtocolAsyncIoFinish(file, &context->Async, &bytes_transferred);
    AkReadReleaseLeases(disk, context);
    if (status != AK_STATUS_SUCCESS) {
        /* 完成失败不再重投：这一批带出去的 ack 已经结算，重投只会带新组装的
           ack，旧 ack 永久丢失。结算后的失败只出现在拆除过程中，宿主不重发
           ack、不读结果。 */
        if (AkAtomicRead(&disk->StopRequested) != 0) {
            return AK_STATUS_SUCCESS;
        }
        return status;
    }
    (void)bytes_transferred;

    if (AkAtomicRead(&disk->StopRequested) != 0) {
        return AK_STATUS_SUCCESS;
    }

    slot_count = context->InflightSlots;
    if ((slot_count == 0u) ||
        (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    result = (PYUMEDISK_READ_BATCH_RESULT)context->Buffer;
    if (result->AckFailureCount != 0u) {
        AkDiskRecordProtocolFailure(
            disk,
            (result->AckFailureStatus != 0)
                ? (AK_STATUS)result->AckFailureStatus
                : AK_STATUS_UNSUCCESSFUL);
    }

    *out_pending_count = result->PendingReadCount;
    *out_idle = (BOOLEAN)(
        (result->EventCount & YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE) != 0u);
    event_count = result->EventCount & ~YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE;
    if (event_count > slot_count) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_UNSUCCESSFUL);
        event_count = 0u;
    }

    if (event_count != 0u) {
        (void)memcpy(
            events,
            context->Buffer + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE,
            (size_t)event_count * sizeof(events[0]));
    }

    max_length = 0u;
    for (index = 0u; index < event_count; ++index) {
        event_statuses[index] = AkReadValidateEvent(disk, &events[index]);
        if (event_statuses[index] != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, event_statuses[index]);
            continue;
        }
        if (events[index].DataLength > max_length) {
            max_length = events[index].DataLength;
        }
    }

    status = AkReadEnsureStride(
        context,
        max_length);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        (void)memset(
            context->Acks,
            0,
            (size_t)event_count * sizeof(context->Acks[0]));
        for (index = 0u; index < event_count; ++index) {
            context->Acks[index].EventId = events[index].EventId;
            context->Acks[index].IoStatus = (LONG)status;
        }
        *out_ack_count = event_count;
        *out_event_count = event_count;
        AkDiskRecordReadSlotCompletion(disk);
        return AK_STATUS_SUCCESS;
    }

    /* The payload area starts after the largest event array this context can
       ever carry, so a shrunk SlotCount still satisfies the driver's offset
       lower bound. */
    payload_base = context->Buffer + AkReadEventBase(context->SlotCapacity);

    for (index = 0u; index < event_count; ++index) {
        YUMEDISK_READ_BATCH_ACK* ack_record;

        ack_record = &context->Acks[index];
        (void)memset(ack_record, 0, sizeof(*ack_record));
        ack_record->EventId = events[index].EventId;
        ack_record->PayloadOffset =
            (UINT32)(ULONG_PTR)(payload_base - context->Buffer) +
            (index * context->PayloadStride);
        ack_record->IoStatus = (LONG)AK_STATUS_SUCCESS;

        if (event_statuses[index] != AK_STATUS_SUCCESS) {
            ack_record->IoStatus = (LONG)event_statuses[index];
            continue;
        }

        if ((disk->Ops.read_source != NULL) &&
            (events[index].DataLength != 0u)) {
            AK_READ_OP read_op;
            const void* source;
            UINT32 source_length;
            AK_STATUS source_status;

            source = NULL;
            source_length = 0u;
            AkReadBuildOp(disk, &events[index], &read_op);
            if (AkDiskGateEnter(disk)) {
                source_status = disk->Ops.read_source(
                    disk->DiskCtx,
                    &read_op,
                    &source,
                    &source_length);
                AkDiskGateLeave(disk);
            } else {
                source_status = AK_STATUS_DEVICE_NOT_READY;
            }

            if ((source_status == AK_STATUS_SUCCESS) &&
                (source != NULL) &&
                (source_length == events[index].DataLength)) {
                ack_record->PayloadVa = (UINT64)(ULONG_PTR)source;
                ack_record->DataLength = source_length;
                context->DirectAckCount += 1u;
                continue;
            }
            if (source_status == AK_STATUS_SUCCESS) {
                /* A success without a usable output is a contract violation;
                   fall back to the copy path instead of losing the read. */
                source_status = AK_STATUS_NOT_SUPPORTED;
            }
            if (source_status != AK_STATUS_NOT_SUPPORTED) {
                ack_record->IoStatus = (LONG)source_status;
                continue;
            }
        }

        {
            AK_READ_OP read_op;
            UINT32 data_length;
            AK_STATUS read_status;

            AkReadBuildOp(disk, &events[index], &read_op);
            data_length = 0u;
            if (AkDiskGateEnter(disk)) {
                read_status = disk->Ops.read_bytes(
                    disk->DiskCtx,
                    &read_op,
                    payload_base + ((size_t)index * context->PayloadStride),
                    &data_length);
                AkDiskGateLeave(disk);
            } else {
                read_status = AK_STATUS_DEVICE_NOT_READY;
            }

            if ((read_status == AK_STATUS_SUCCESS) &&
                (data_length != events[index].DataLength)) {
                read_status = AK_STATUS_UNSUCCESSFUL;
            }
            ack_record->IoStatus = (LONG)read_status;
            ack_record->DataLength =
                (read_status == AK_STATUS_SUCCESS) ? data_length : 0u;
        }
    }

    *out_ack_count = event_count;
    *out_event_count = event_count;
    AkDiskRecordReadSlotCompletion(disk);
    return AK_STATUS_SUCCESS;
}

static BOOLEAN AkReadRetryReady(
    UINT64 retry_tick)
{
    return (retry_tick == 0ull) || (AkTickMs() >= retry_tick);
}

static AK_STATUS AkReadContextInitialize(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* context,
    UINT32 worker_index)
{
    AK_STATUS status;
    UINT32 slot_count;
    UINT32 stride;
    UINT32 capacity;

    (void)memset(context, 0, sizeof(*context));
    slot_count = (UINT32)AkAtomicRead(&disk->ReadBatchCapacity);
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS) {
        slot_count = (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS;
    }
    stride = disk->Params.SectorSize;
    capacity = 0u;
    status = AkReadBufferSize(slot_count, stride, &capacity);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    context->Buffer = (BYTE*)AkAllocZero(capacity);
    if (context->Buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    context->BufferCapacity = capacity;
    context->PayloadStride = stride;
    context->SlotCapacity = slot_count;
    context->GroupId = worker_index + 1u;

    status = AkProtocolMessageAllocate(
        YumeDiskCommandReadBatch,
        (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS),
        (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS),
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

static void AkReadContextDestroy(
    AK_READ_BATCH_CONTEXT* context)
{
    AkProtocolAsyncIoDestroy(&context->Async);
    AkProtocolMessageRelease(&context->Request);
    AkFree(context->Buffer);
    context->Buffer = NULL;
}

static DWORD WINAPI AkReadWorkerThreadProc(
    LPVOID parameter)
{
    AK_READ_WORKER* worker;
    AK_DISK* disk;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;
    HANDLE start_handles[2];

    worker = (AK_READ_WORKER*)parameter;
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
            AkReadContextDestroy(&worker->Batch);
            return 0u;
        }
        if (start_wait == (WAIT_OBJECT_0 + 1u)) {
            AkReadContextDestroy(&worker->Batch);
            return 0u;
        }
    }
    if (AkAtomicRead(&disk->StopRequested) != 0) {
        AkReadContextDestroy(&worker->Batch);
        return 0u;
    }

    status = AkSessionGetTransport(disk->Session, &file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        AkReadContextDestroy(&worker->Batch);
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

        if ((!worker->ShuttingDown) &&
            (!worker->Batch.Active) &&
            AkReadRetryReady(worker->Batch.RetryTick)) {
            status = AkReadIssue(
                disk,
                file,
                session_id,
                &worker->Batch,
                worker->Batch.Acks,
                worker->AckCount);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                worker->ShuttingDown = TRUE;
                AkReadReleaseLeases(disk, &worker->Batch);
                worker->AckCount = 0u;
            } else if (worker->Batch.Active) {
                worker->AckCount = 0u;
            }
        }

        if (worker->ShuttingDown && !worker->CancelIssued) {
            if (worker->Batch.Active) {
                (void)AkProtocolAsyncIoCancel(file, &worker->Batch.Async);
                if (worker->Batch.BatchId != 0ull) {
                    (void)AkProtocolCancelSlot(
                        file,
                        session_id,
                        disk->Handle,
                        YumeDiskSlotTypeRead,
                        worker->Batch.BatchId);
                }
            }
            worker->CancelIssued = TRUE;
        }

        if (worker->Batch.Active &&
            (WaitForSingleObject(
                worker->Batch.Async.Overlapped.hEvent,
                0u) == WAIT_OBJECT_0)) {
            UINT32 completed_ack_count;
            UINT32 completed_event_count;
            UINT32 completed_pending_count;
            UINT32 inflight_slot_count;
            BOOLEAN completed_idle;

            inflight_slot_count = worker->Batch.InflightSlots;
            completed_ack_count = 0u;
            completed_event_count = 0u;
            completed_pending_count = 0u;
            completed_idle = FALSE;
            status = AkReadHandleCompletion(
                disk,
                file,
                &worker->Batch,
                &completed_ack_count,
                &completed_event_count,
                &completed_pending_count,
                &completed_idle);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                worker->ShuttingDown = TRUE;
                AkReadReleaseLeases(disk, &worker->Batch);
                worker->AckCount = 0u;
            } else {
                worker->AckCount = completed_ack_count;
                if (completed_event_count != 0u) {
                    worker->WaitMs = AK_SLOT_POLL_MS;
                    drained = TRUE;
                    if (completed_event_count < inflight_slot_count) {
                        if (!completed_idle) {
                            worker->PartialFlushStreak += 1u;
                            if (worker->PartialFlushStreak >= 3u) {
                                AkDiskShrinkReadBatchSlots(
                                    disk,
                                    completed_event_count);
                            }
                        }
                    } else {
                        worker->PartialFlushStreak = 0u;
                        if (completed_pending_count >= inflight_slot_count) {
                            AkDiskGrowReadBatchSlots(
                                disk,
                                (LONG)worker->Batch.SlotCapacity,
                                completed_pending_count);
                        }
                    }
                } else {
                    /* An empty completion is not proof of a too-large batch.
                       Repost immediately, exactly like the pre-rewrite worker:
                       the posted batch lets the driver fill the next read as
                       soon as it arrives; the wait window before the next
                       flush still bounds the idle loop. */
                    drained = TRUE;
                }
            }
        }

        if (drained && !worker->ShuttingDown) {
            continue;
        }

        if (!worker->Batch.Active) {
            if (worker->ShuttingDown) {
                break;
            }
            (void)WaitForSingleObject(disk->StopEvent, worker->WaitMs);
            continue;
        }

        {
            HANDLE wait_handles[2];
            UINT32 wait_count;
            DWORD wait_status;
            DWORD wait_timeout;

            wait_handles[0] = worker->Batch.Async.Overlapped.hEvent;
            wait_count = 1u;
            wait_timeout = INFINITE;
            if (!worker->ShuttingDown) {
                wait_handles[1] = disk->StopEvent;
                wait_count = 2u;
                wait_timeout = worker->WaitMs;
            }

            wait_status = WaitForMultipleObjects(
                wait_count,
                wait_handles,
                FALSE,
                wait_timeout);
            if (wait_status == WAIT_TIMEOUT) {
                if (!worker->ShuttingDown) {
                    if (AkDiskTryClaimReadFlush(disk)) {
                        status = AkProtocolFlushReadBatches(
                            file,
                            session_id,
                            disk->Handle);
                        if ((status != AK_STATUS_SUCCESS) &&
                            (AkAtomicRead(&disk->StopRequested) == 0)) {
                            AkDiskRecordCommandFailure(disk, status);
                        }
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

    AkReadReleaseLeases(disk, &worker->Batch);
    AkReadContextDestroy(&worker->Batch);
    return 0u;
}

AK_STATUS AkReadPlaneStart(
    AK_DISK* disk)
{
    AK_READ_WORKER* workers;
    UINT32 count;
    UINT32 index;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    count = disk->ReadWorkerCount;
    if (count == 0u) {
        return AK_STATUS_SUCCESS;
    }

    workers = (AK_READ_WORKER*)AkAllocZero(
        (size_t)count * sizeof(workers[0]));
    if (workers == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->ReadWorkers = workers;
    for (index = 0u; index < count; ++index) {
        AK_STATUS status;

        workers[index].Disk = disk;
        workers[index].Index = index;
        workers[index].WaitMs = AK_SLOT_POLL_MS;
        status = AkReadContextInitialize(disk, &workers[index].Batch, index);
        if (status != AK_STATUS_SUCCESS) {
            UINT32 cleanup;

            for (cleanup = 0u; cleanup <= index; ++cleanup) {
                AkReadContextDestroy(&workers[cleanup].Batch);
            }
            AkFree(workers);
            disk->ReadWorkers = NULL;
            disk->ReadWorkerCount = 0u;
            return status;
        }
    }

    for (index = 0u; index < count; ++index) {
        workers[index].Thread = CreateThread(
            NULL,
            0u,
            AkReadWorkerThreadProc,
            &workers[index],
            0u,
            NULL);
        if (workers[index].Thread == NULL) {
            AkDiskSignalStop(disk);
            SetEvent(disk->StartEvent);
            AkReadPlaneJoin(disk);
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return AK_STATUS_SUCCESS;
}

void AkReadPlaneJoin(
    AK_DISK* disk)
{
    AK_READ_WORKER* workers;
    UINT32 count;
    UINT32 index;

    if ((disk == NULL) || (disk->ReadWorkers == NULL)) {
        return;
    }

    workers = disk->ReadWorkers;
    count = disk->ReadWorkerCount;
    for (index = 0u; index < count; ++index) {
        if (workers[index].Thread != NULL) {
            (void)WaitForSingleObject(workers[index].Thread, INFINITE);
            CloseHandle(workers[index].Thread);
            workers[index].Thread = NULL;
        } else {
            /* The thread was never created, so this context has no owner. */
            AkReadContextDestroy(&workers[index].Batch);
        }
    }

    AkFree(workers);
    disk->ReadWorkers = NULL;
    disk->ReadWorkerCount = 0u;
}
