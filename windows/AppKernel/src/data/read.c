#include "data/read.h"

#include "data/tuning.h"

_Static_assert(YUMEDISK_READ_BATCH_MAX_SLOTS <= YUMEDISK_READ_BATCH_MAX_ACKS,
               "Each read slot needs an ACK");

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

static AK_STATUS AkReadIssue(
    AK_DISK* disk,
    HANDLE file,
    UINT64 session_id,
    AK_BATCH_CONTEXT* context)
{
    AK_STATUS status;
    UINT32 slot_count;
    PYUMEDISK_READ_BATCH_RESULT result;

    slot_count = AkBatchSlotCount((UINT32)AkAtomicRead(&disk->ReadBatch.Active), context->MaxSlotCount);

    status = AkProtocolPrepareReadBatch(
        &context->Request,
        session_id,
        disk->Handle,
        AkSessionNextTxId(disk->Session),
        context->AckCount,
        slot_count,
        context->GroupId);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    result = (PYUMEDISK_READ_BATCH_RESULT)context->Buffer;
    (void)memset(result, 0, sizeof(*result));

    status = AkBatchSubmit(context, file, disk->Session, AkReadOutputSize(context, slot_count));
    if (status == AK_STATUS_SUCCESS && context->Async.Active) {
        (void)InterlockedIncrement64(&disk->Stats.ReadSlotPosts);
    }
    return status;
}

static AK_STATUS AkReadFillPayload(
    AK_DISK* disk,
    AK_BATCH_CONTEXT* context,
    const YUMEDISK_READ_SLOT_EVENT* event,
    YUMEDISK_READ_BATCH_ACK* ack)
{
    AK_READ_OP op;
    AK_STATUS status;
    UINT32 length = 0u;

    AkReadBuildOp(disk, event, &op);
    if ((disk->Ops.read_source != NULL) && (event->DataLength != 0u)) {
        const void* source = NULL;
        UINT32 source_length = 0u;

        if (!AkDiskGateEnter(disk)) {
            return AK_STATUS_DEVICE_NOT_READY;
        }
        status = disk->Ops.read_source(disk->DiskCtx, &op, &source, &source_length);
        AkDiskGateLeave(disk);

        if (status == AK_STATUS_SUCCESS) {
            if ((source != NULL) && (source_length == event->DataLength)) {
                ack->PayloadVa = (UINT64)(ULONG_PTR)source;
                ack->DataLength = source_length;
                context->DirectLeaseCount += 1u;
                return AK_STATUS_SUCCESS;
            }
            /* 宿主未给出可用的直接读地址，改用拷贝读取。 */
        } else if (status != AK_STATUS_NOT_SUPPORTED) {
            return status;
        }
    }

    if (!AkDiskGateEnter(disk)) {
        return AK_STATUS_DEVICE_NOT_READY;
    }
    status = disk->Ops.read_bytes(
        disk->DiskCtx, &op, context->Buffer + ack->PayloadOffset, &length);
    AkDiskGateLeave(disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    if (length != event->DataLength) {
        return AK_STATUS_UNSUCCESSFUL;
    }
    ack->DataLength = length;
    return AK_STATUS_SUCCESS;
}

static void AkReadBuildAcks(
    AK_DISK* disk,
    AK_BATCH_CONTEXT* context,
    UINT32 event_count)
{
    YUMEDISK_READ_SLOT_EVENT events[YUMEDISK_READ_BATCH_MAX_SLOTS];
    YUMEDISK_READ_BATCH_ACK* acks = AkProtocolReadAcks(&context->Request);
    UINT32 max_length = 0u;
    UINT32 payload_base = AkReadPayloadBase(context->MaxSlotCount);
    UINT32 index;
    AK_STATUS status;

    /* AkBatchReserve 可能释放原结果缓冲区，先保存事件。 */
    (void)memcpy(events, context->Buffer + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE,
                 (size_t)event_count * sizeof(events[0]));
    (void)memset(acks, 0, (size_t)event_count * sizeof(*acks));
    for (index = 0u; index < event_count; ++index) {
        YUMEDISK_READ_BATCH_ACK* ack = &acks[index];

        ack->EventId = events[index].EventId;
        ack->IoStatus = AkReadValidateEvent(disk, &events[index]);
        if (ack->IoStatus != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, ack->IoStatus);
        } else if (events[index].DataLength > max_length) {
            max_length = events[index].DataLength;
        }
    }

    status = AkBatchReserve(context, payload_base, max_length);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        for (index = 0u; index < event_count; ++index) {
            acks[index].IoStatus = status;
        }
        return;
    }

    /* 即使本次只投递部分槽位，载荷仍从最大事件数组之后开始。 */
    for (index = 0u; index < event_count; ++index) {
        YUMEDISK_READ_BATCH_ACK* ack = &acks[index];

        ack->PayloadOffset = payload_base + (index * context->SlotStride);
        if (ack->IoStatus == AK_STATUS_SUCCESS) {
            ack->IoStatus = AkReadFillPayload(disk, context, &events[index], ack);
        }
    }
}

static AK_STATUS AkReadHandleCompletion(AK_DISK* disk, HANDLE file, AK_BATCH_CONTEXT* context)
{
    const YUMEDISK_READ_BATCH* posted = (const YUMEDISK_READ_BATCH*)context->Request.Message->Payload;
    UINT32 posted_count = posted->SlotCount;
    const YUMEDISK_READ_BATCH_RESULT* result;
    UINT32 event_count, pending_count;
    BOOLEAN idle;
    AK_BATCH_ADJUSTMENT adjustment;
    AK_STATUS status;

    status = AkProtocolAsyncIoFinish(file, &context->Async, NULL);
    /* A pending IOCTL is not proof that the miniport consumed its ACKs. */
    AkBatchReleaseLeases(disk, context, disk->Ops.release_read_sources);
    /* 停止时跳过本批结果，不重发上一批 ACK。 */
    if (AkAtomicRead(&disk->StopRequested) != 0) {
        return AK_STATUS_SUCCESS;
    }
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    if ((posted_count == 0u) || (posted_count > context->MaxSlotCount)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    result = (const YUMEDISK_READ_BATCH_RESULT*)context->Buffer;
    if (result->AckFailureCount != 0u) {
        AkDiskRecordProtocolFailure(
            disk,
            (result->AckFailureStatus != 0)
                ? (AK_STATUS)result->AckFailureStatus
                : AK_STATUS_UNSUCCESSFUL);
    }

    /* 构造 ACK 时可能扩容并释放 result，先取出调节所需的字段。 */
    pending_count = result->PendingReadCount;
    idle = (BOOLEAN)(
        (result->EventCount & YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE) != 0u);
    event_count = result->EventCount & ~YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE;
    if (event_count > posted_count) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_UNSUCCESSFUL);
        event_count = 0u;
    } else if (event_count != 0u) {
        AkReadBuildAcks(disk, context, event_count);
    }

    context->AckCount = event_count;
    (void)InterlockedIncrement64(&disk->Stats.ReadSlotCompletions);
    adjustment = AkBatchRecordFill(
        posted_count, event_count, pending_count, idle, &context->PartialFlushStreak);
    AkTuneReadBatch(disk, adjustment, context->MaxSlotCount, event_count, pending_count);
    return AK_STATUS_SUCCESS;
}

static DWORD WINAPI AkReadWorkerThreadProc(
    LPVOID parameter)
{
    AK_READ_WORKER* worker = (AK_READ_WORKER*)parameter;
    AK_DISK* disk = worker->Disk;
    AK_BATCH_CONTEXT* batch = &worker->Batch;
    HANDLE file;
    UINT64 session_id;
    AK_STATUS status;
    DWORD wait_ms = AK_SLOT_POLL_MS;
    HANDLE wait_handles[2];

    if (!AkDiskWaitForWorkerStart(disk, &file, &session_id)) {
        AkBatchDestroy(batch);
        return 0u;
    }

    wait_handles[0] = batch->Async.Overlapped.hEvent;
    wait_handles[1] = disk->StopEvent;
    while (AkAtomicRead(&disk->StopRequested) == 0) {
        DWORD wait;
        if (!batch->Async.Active && AkRetryReady(batch->RetryTick)) {
            status = AkReadIssue(disk, file, session_id, batch);
            if (status != AK_STATUS_SUCCESS) {
                goto failed;
            }
        }
        if (!batch->Async.Active) {
            if (WaitForSingleObject(disk->StopEvent, wait_ms) == WAIT_FAILED) {
                status = AkStatusFromWin32(GetLastError());
                goto failed;
            }
            continue;
        }

        wait = WaitForMultipleObjects(2u, wait_handles, FALSE, wait_ms);
        if (wait == WAIT_OBJECT_0 + 1u) {
            break;
        }
        if (wait == WAIT_TIMEOUT) {
            if (AkBatchTryClaimFlush(&disk->ReadBatch)) {
                status = AkProtocolFlushReadBatches(file, session_id, disk->Handle);
                if ((status != AK_STATUS_SUCCESS) && (AkAtomicRead(&disk->StopRequested) == 0)) {
                    AkDiskRecordCommandFailure(disk, status);
                }
            }
            wait_ms = AkBackoffWait(wait_ms);
            continue;
        }
        if (wait != WAIT_OBJECT_0) {
            status = AkStatusFromWin32(GetLastError());
            goto failed;
        }

        status = AkReadHandleCompletion(disk, file, batch);
        if (status != AK_STATUS_SUCCESS) {
            goto failed;
        }
        if (batch->AckCount != 0u) {
            wait_ms = AK_SLOT_POLL_MS;
        }
    }
    goto cleanup;

failed:
    AkDiskRecordCommandFailure(disk, status);
    AkDiskSetBroken(disk, status);
cleanup:
    if (batch->Async.Active) {
        AkProtocolCancelBatch(file, &batch->Async, &batch->Request);
        (void)AkProtocolAsyncIoFinish(file, &batch->Async, NULL);
    }
    AkBatchReleaseLeases(disk, batch, disk->Ops.release_read_sources);
    AkBatchDestroy(batch);
    return 0u;
}

AK_STATUS AkReadPlaneStart(
    AK_DISK* disk)
{
    AK_READ_WORKER* workers;
    UINT32 count = disk->Params.ReadWorkerCount;
    UINT32 slots = AkBatchCapacity(disk->Params.QueueDepth, count, YUMEDISK_READ_BATCH_MAX_SLOTS);
    UINT32 index;

    disk->ReadBatch.Active = (LONG)AkBatchSlotCount(AK_INITIAL_BATCH_ACTIVE_SLOTS, slots);
    workers = (AK_READ_WORKER*)AkAllocZero((size_t)count * sizeof(*workers));
    if (workers == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Disk rollback joins started threads and destroys every unclaimed batch. */
    disk->ReadWorkers = workers;
    for (index = 0u; index < count; ++index) {
        AK_STATUS status;

        workers[index].Disk = disk;
        status = AkBatchInitialize(&workers[index].Batch, index, slots, disk->Params.SectorSize,
            AkReadPayloadBase(slots), (ULONG)YUMEDISK_READ_BATCH_SIZE(slots));
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }
    }

    for (index = 0u; index < count; ++index) {
        workers[index].Thread = AkStartThread(AkReadWorkerThreadProc, &workers[index]);
        if (workers[index].Thread == NULL) {
            return AK_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return AK_STATUS_SUCCESS;
}

void AkReadPlaneJoin(AK_DISK* disk)
{
    UINT32 index;

    for (index = 0u; index < disk->Params.ReadWorkerCount; ++index) {
        AK_READ_WORKER* worker = &disk->ReadWorkers[index];
        if (worker->Thread != NULL) {
            AkJoinThread(&worker->Thread);
        } else {
            AkBatchDestroy(&worker->Batch);
        }
    }
    AkFree(disk->ReadWorkers);
    disk->ReadWorkers = NULL;
}
