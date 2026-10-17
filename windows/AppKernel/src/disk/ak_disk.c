#include "disk/ak_disk.h"

#include "event/ak_event.h"
#include "protocol/ak_protocol.h"
#include "session/ak_session.h"

#include <stdio.h>
#include <string.h>

#define AK_DISK_WORKER_KIND_READ 1u
#define AK_DISK_WORKER_KIND_WRITE 2u
#define AK_DISK_WORKER_KIND_ACK 3u
#define AK_DISK_WORKER_KIND_EVENT 4u

#define AK_DISK_SLOT_ENGINE_POLL_MS 10u
#define AK_DISK_RECOVERABLE_RETRY_DELAY_MS 10u

/* 一个槽一份上下文：读事件、载荷和下一次投递共用同一个请求。
   SlotBuffer 布局固定为 [YUMEDISK_READ_SLOT_EVENT][载荷]，整块作为 IOCTL 的输出缓冲，
   所以驱动侧回填的事件和 ack 要搬的载荷共用一次 MDL 锁定。 */
typedef struct AK_READ_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    YUMEDISK_READ_SLOT_EVENT Event;
    BYTE* SlotBuffer;
    UINT32 SlotBufferCapacity;
    UINT32 PayloadCapacity;
    UINT64 SlotId;
    AK_STATUS IoStatus;
    UINT32 DataLength;
    BOOLEAN Active;
    BOOLEAN AckPending;
    DWORD RetryTick;
    /* 临时测量字段：本槽投出时刻，用于统计投槽到收到读事件的时间。 */
    UINT64 PostTick;
} AK_READ_SLOT_CONTEXT;

typedef struct AK_WRITE_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    BYTE* SlotBuffer;
    UINT32 SlotBufferCapacity;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
} AK_WRITE_SLOT_CONTEXT;

typedef struct AK_EVENT_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    YUMEDISK_DISK_EVENT Event;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
} AK_EVENT_SLOT_CONTEXT;

typedef struct AK_WRITE_ACK_FLUSH_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    YUMEDISK_WRITE_ACK_RANGE* Ranges;
    UINT32 RangeCount;
    UINT32 RangeCapacity;
    DWORD RetryTick;
    BOOLEAN Active;
    BOOLEAN HasPayload;
} AK_WRITE_ACK_FLUSH_CONTEXT;

typedef struct AK_WRITE_ACK_NODE {
    YUMEDISK_WRITE_ACK_RANGE Range;
    struct AK_WRITE_ACK_NODE* Next;
} AK_WRITE_ACK_NODE;

typedef struct AK_WRITE_EVENT_RECORD {
    UINT64 EventId;
    UINT32 TotalSeq;
    UINT32 AckedSeqCount;
    AK_STATUS FinalStatus;
    BOOLEAN FinalFailed;
    BOOLEAN FinalResponseQueued;
    struct AK_WRITE_EVENT_RECORD* Next;
} AK_WRITE_EVENT_RECORD;

static void AkDiskFreeWorkerArrays(
    AK_DISK* disk);

static void AkDiskStopWorkers(
    AK_DISK* disk);

static void AkDiskSignalWorkerStop(
    AK_DISK* disk);

static void AkDiskRecordFinalWriteCommitted(
    AK_DISK* disk);

static void AkDiskRecordFinalWriteRejected(
    AK_DISK* disk);

static void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status);

static DWORD AkDiskGetRetryTick(void)
{
    return GetTickCount() + AK_DISK_RECOVERABLE_RETRY_DELAY_MS;
}

static BOOLEAN AkDiskIsRetryReady(
    DWORD retry_tick)
{
    DWORD now;
    LONG delta;

    if (retry_tick == 0u) {
        return TRUE;
    }

    now = GetTickCount();
    delta = (LONG)(now - retry_tick);
    return (BOOLEAN)(delta >= 0);
}

static BOOLEAN AkDiskIsStopRequested(
    const AK_DISK* disk)
{
    DWORD wait_status;

    if ((disk == NULL) || (disk->StopEvent == NULL)) {
        return TRUE;
    }

    wait_status = WaitForSingleObject(disk->StopEvent, 0u);
    return (BOOLEAN)(wait_status == WAIT_OBJECT_0);
}

static BOOLEAN AkDiskIsRecoverableSlotStatus(
    AK_STATUS status)
{
    return (BOOLEAN)((status == AK_STATUS_DEVICE_NOT_READY) ||
                     (status == AK_STATUS_CANCELLED));
}

static BOOLEAN AkDiskIsRecoverableWriteAckStatus(
    AK_STATUS status)
{
    return (BOOLEAN)(AkDiskIsRecoverableSlotStatus(status) ||
                     (status == AK_STATUS_NOT_FOUND));
}

static BOOLEAN AkDiskIsRecoverableEventSlotStatus(
    AK_STATUS status)
{
    return (BOOLEAN)(AkDiskIsRecoverableSlotStatus(status) ||
                     (status == AK_STATUS_NOT_FOUND));
}

static UINT32 AkDiskComputeWriteWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index)
{
    UINT32 worker_count;
    UINT32 base_count;
    UINT32 remainder;

    worker_count = (UINT32)disk->Params.WriteWorkerCount;
    if (worker_count == 0u) {
        return 0u;
    }

    base_count = disk->Params.QueueDepth / worker_count;
    remainder = disk->Params.QueueDepth % worker_count;
    if (worker_index < remainder) {
        base_count += 1u;
    }

    return base_count;
}

static AK_STATUS AkDiskEmitWriteFinalEvent(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS final_status,
    BOOLEAN committed)
{
    AK_RESPONSE response_record;
    AK_STATUS status;

    (void)memset(&response_record, 0, sizeof(response_record));
    response_record.Type = committed ? AkResponseWriteFinalCommitted : AkResponseWriteFinalRejected;
    response_record.TargetId = disk->State.TargetId;
    response_record.DiskRuntimeId = disk->State.DiskRuntimeId;
    response_record.EventId = event_id;
    response_record.TotalSeq = total_seq;
    response_record.Status = final_status;

    status = AkResponseQueuePush(disk->Session, &response_record);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (committed) {
        AkDiskRecordFinalWriteCommitted(disk);
    } else {
        AkDiskRecordFinalWriteRejected(disk);
    }

    return AK_STATUS_SUCCESS;
}

static AK_WRITE_EVENT_RECORD* AkDiskFindActiveWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT_RECORD* record;

    record = disk->ActiveWriteEvents;
    while (record != NULL) {
        if (record->EventId == event_id) {
            return record;
        }

        record = record->Next;
    }

    return NULL;
}

static AK_WRITE_EVENT_RECORD* AkDiskFindFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id)
{
    AK_WRITE_EVENT_RECORD* record;

    record = disk->FinalizedWriteEventsHead;
    while (record != NULL) {
        if (record->EventId == event_id) {
            return record;
        }

        record = record->Next;
    }

    return NULL;
}

static AK_STATUS AkDiskRememberFinalizedWriteEventLocked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS final_status,
    BOOLEAN final_failed)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_WRITE_EVENT_RECORD* old_record;

    record = AkDiskFindFinalizedWriteEventLocked(disk, event_id);
    if (record != NULL) {
        record->TotalSeq = total_seq;
        record->FinalStatus = final_status;
        record->FinalFailed = final_failed;
        record->FinalResponseQueued = TRUE;
        return AK_STATUS_SUCCESS;
    }

    record = (AK_WRITE_EVENT_RECORD*)AkAllocZero(sizeof(*record));
    if (record == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    record->EventId = event_id;
    record->TotalSeq = total_seq;
    record->AckedSeqCount = total_seq;
    record->FinalStatus = final_status;
    record->FinalFailed = final_failed;
    record->FinalResponseQueued = TRUE;
    record->Next = NULL;

    if (disk->FinalizedWriteEventsTail != NULL) {
        disk->FinalizedWriteEventsTail->Next = record;
    } else {
        disk->FinalizedWriteEventsHead = record;
    }
    disk->FinalizedWriteEventsTail = record;
    disk->FinalizedWriteEventCount += 1u;

    while (disk->FinalizedWriteEventCount > disk->Params.QueueDepth) {
        old_record = disk->FinalizedWriteEventsHead;
        if (old_record == NULL) {
            break;
        }

        disk->FinalizedWriteEventsHead = old_record->Next;
        if (disk->FinalizedWriteEventsHead == NULL) {
            disk->FinalizedWriteEventsTail = NULL;
        }
        disk->FinalizedWriteEventCount -= 1u;
        AkFree(old_record);
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskFinalizeWriteEventLocked(
    AK_DISK* disk,
    AK_WRITE_EVENT_RECORD* record,
    AK_STATUS final_status,
    BOOLEAN final_failed)
{
    AK_STATUS status;

    if ((disk == NULL) || (record == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (record->FinalResponseQueued) {
        return AK_STATUS_SUCCESS;
    }

    record->FinalFailed = final_failed;
    record->FinalStatus = final_status;
    status = AkDiskEmitWriteFinalEvent(
        disk,
        record->EventId,
        record->TotalSeq,
        final_status,
        (BOOLEAN)!final_failed);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    record->FinalResponseQueued = TRUE;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskEnsureWriteEventTracked(
    AK_DISK* disk,
    UINT64 event_id,
    UINT32 total_seq,
    AK_STATUS* out_existing_final_status)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_STATUS status;

    if ((disk == NULL) || (event_id == 0ull) || (total_seq == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (out_existing_final_status != NULL) {
        *out_existing_final_status = AK_STATUS_SUCCESS;
    }

    AcquireSRWLockExclusive(&disk->WriteTrackLock);

    record = AkDiskFindFinalizedWriteEventLocked(disk, event_id);
    if (record != NULL) {
        if (out_existing_final_status != NULL) {
            *out_existing_final_status = record->FinalStatus;
        }
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_ALREADY_EXISTS;
    }

    record = AkDiskFindActiveWriteEventLocked(disk, event_id);
    if (record != NULL) {
        if (record->TotalSeq != total_seq) {
            ReleaseSRWLockExclusive(&disk->WriteTrackLock);
            return AK_STATUS_INVALID_PARAMETER;
        }

        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_SUCCESS;
    }

    record = (AK_WRITE_EVENT_RECORD*)AkAllocZero(sizeof(*record));
    if (record == NULL) {
        ReleaseSRWLockExclusive(&disk->WriteTrackLock);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    record->EventId = event_id;
    record->TotalSeq = total_seq;
    record->AckedSeqCount = 0u;
    record->FinalStatus = AK_STATUS_SUCCESS;
    record->FinalFailed = FALSE;
    record->FinalResponseQueued = FALSE;
    record->Next = disk->ActiveWriteEvents;
    disk->ActiveWriteEvents = record;

    ReleaseSRWLockExclusive(&disk->WriteTrackLock);
    status = AK_STATUS_SUCCESS;
    return status;
}

static void AkDiskFreeWriteEventList(
    AK_WRITE_EVENT_RECORD* head)
{
    AK_WRITE_EVENT_RECORD* record;
    AK_WRITE_EVENT_RECORD* next_record;

    record = head;
    while (record != NULL) {
        next_record = record->Next;
        AkFree(record);
        record = next_record;
    }
}

static void AkDiskFreeWriteAckList(
    AK_WRITE_ACK_NODE* head)
{
    AK_WRITE_ACK_NODE* node;
    AK_WRITE_ACK_NODE* next_node;

    node = head;
    while (node != NULL) {
        next_node = node->Next;
        AkFree(node);
        node = next_node;
    }
}

static AK_STATUS AkDiskEnqueueWriteAckRange(
    AK_DISK* disk,
    const YUMEDISK_WRITE_ACK_RANGE* range)
{
    AK_WRITE_ACK_NODE* node;

    if ((disk == NULL) || (range == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    node = (AK_WRITE_ACK_NODE*)AkAllocZero(sizeof(*node));
    if (node == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    node->Range = *range;
    node->Next = NULL;

    AcquireSRWLockExclusive(&disk->WriteAckLock);
    if (disk->WriteAckTail != NULL) {
        disk->WriteAckTail->Next = node;
    } else {
        disk->WriteAckHead = node;
    }
    disk->WriteAckTail = node;
    disk->PendingWriteAckCount += 1u;
    ReleaseSRWLockExclusive(&disk->WriteAckLock);

    if (disk->WriteAckWakeEvent != NULL) {
        SetEvent(disk->WriteAckWakeEvent);
    }

    return AK_STATUS_SUCCESS;
}

static UINT32 AkDiskStealWriteAckRanges(
    AK_DISK* disk,
    YUMEDISK_WRITE_ACK_RANGE* ranges,
    UINT32 max_range_count)
{
    UINT32 count;

    if ((disk == NULL) || (ranges == NULL) || (max_range_count == 0u)) {
        return 0u;
    }

    count = 0u;

    AcquireSRWLockExclusive(&disk->WriteAckLock);
    while ((disk->WriteAckHead != NULL) && (count < max_range_count)) {
        AK_WRITE_ACK_NODE* node;

        node = disk->WriteAckHead;
        disk->WriteAckHead = node->Next;
        if (disk->WriteAckHead == NULL) {
            disk->WriteAckTail = NULL;
        }
        if (disk->PendingWriteAckCount > 0u) {
            disk->PendingWriteAckCount -= 1u;
        }

        ranges[count] = node->Range;
        count += 1u;
        AkFree(node);
    }

    if (disk->WriteAckHead == NULL && disk->WriteAckWakeEvent != NULL) {
        ResetEvent(disk->WriteAckWakeEvent);
    }
    ReleaseSRWLockExclusive(&disk->WriteAckLock);

    return count;
}

static UINT32 AkDiskQueryPendingWriteAckCount(
    AK_DISK* disk)
{
    UINT32 count;

    if (disk == NULL) {
        return 0u;
    }

    AcquireSRWLockShared(&disk->WriteAckLock);
    count = disk->PendingWriteAckCount;
    ReleaseSRWLockShared(&disk->WriteAckLock);
    return count;
}

static void AkDiskClearPendingWriteAcks(
    AK_DISK* disk)
{
    AK_WRITE_ACK_NODE* head;

    if (disk == NULL) {
        return;
    }

    AcquireSRWLockExclusive(&disk->WriteAckLock);
    head = disk->WriteAckHead;
    disk->WriteAckHead = NULL;
    disk->WriteAckTail = NULL;
    disk->PendingWriteAckCount = 0u;
    if (disk->WriteAckWakeEvent != NULL) {
        ResetEvent(disk->WriteAckWakeEvent);
    }
    ReleaseSRWLockExclusive(&disk->WriteAckLock);

    AkDiskFreeWriteAckList(head);
}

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
    const YUMEDISK_WRITE_SLOT_HEADER* header)
{
    AK_WRITE_OP write_op;
    AK_STATUS status;
    AK_STATUS existing_final_status;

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

    status = disk->DiskOps.stage_write(
        disk->DiskCtx,
        &write_op,
        header->DataLength == 0u ? NULL : header->Data,
        header->DataLength);
    return status;
}

static AK_STATUS AkDiskInitializeWriteSlotContext(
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

    slot_context->SlotBuffer = (BYTE*)AkAllocZero(slot_capacity);
    if (slot_context->SlotBuffer == NULL) {
        AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
        AkProtocolMessageRelease(&slot_context->RequestBuffer);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    slot_context->SlotBufferCapacity = slot_capacity;
    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroyWriteSlotContext(
    AK_WRITE_SLOT_CONTEXT* slot_context)
{
    if (slot_context == NULL) {
        return;
    }

    AkFree(slot_context->SlotBuffer);
    slot_context->SlotBuffer = NULL;
    slot_context->SlotBufferCapacity = 0u;
    AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
    AkProtocolMessageRelease(&slot_context->RequestBuffer);
}

static AK_STATUS AkDiskInitializeEventSlotContext(
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;

    (void)memset(slot_context, 0, sizeof(*slot_context));

    status = AkProtocolMessageAllocate(
        YumeDiskCommandPostEventSlot,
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

    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroyEventSlotContext(
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    if (slot_context == NULL) {
        return;
    }

    AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
    AkProtocolMessageRelease(&slot_context->RequestBuffer);
}

static AK_STATUS AkDiskValidateDiskEvent(
    const YUMEDISK_DISK_EVENT* event_record)
{
    if (event_record == NULL || event_record->Reserved0 != 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_INVALID_PARAMETER;
}

static AK_STATUS AkDiskPostEventSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    UINT64 slot_id;

    slot_id = AkSessionAllocateTxId(disk->Session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    slot_context->SlotId = slot_id;
    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));

    status = AkProtocolPreparePostEventSlot(
        &slot_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        slot_id);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        return status;
    }

    status = AkProtocolAsyncIoBegin(
        control_file,
        slot_context->RequestBuffer.Message,
        slot_context->RequestBuffer.Size,
        &slot_context->Event,
        (DWORD)sizeof(slot_context->Event),
        &slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    slot_context->Active = TRUE;
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskHandleEventSlotCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_EVENT_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    DWORD bytes_transferred;

    slot_context->Active = FALSE;
    slot_context->SlotId = 0ull;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &slot_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
            slot_context->RetryTick = 0u;
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableEventSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;
    if (AkDiskIsStopRequested(disk)) {
        (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
        slot_context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    status = AkDiskValidateDiskEvent(&slot_context->Event);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordProtocolFailure(disk, status);
        (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
        slot_context->RetryTick = 0u;
        return AK_STATUS_SUCCESS;
    }

    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskInitializeWriteAckFlushContext(
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context,
    UINT32 max_ranges)
{
    AK_STATUS status;
    ULONG payload_capacity;

    (void)memset(ack_context, 0, sizeof(*ack_context));

    payload_capacity = AkProtocolWriteAckBatchPayloadSize(max_ranges);
    status = AkProtocolMessageAllocate(
        YumeDiskCommandWriteAckBatch,
        0u,
        payload_capacity,
        &ack_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&ack_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&ack_context->RequestBuffer);
        return status;
    }

    ack_context->Ranges = (YUMEDISK_WRITE_ACK_RANGE*)AkAllocZero(
        (size_t)max_ranges * sizeof(YUMEDISK_WRITE_ACK_RANGE));
    if (ack_context->Ranges == NULL) {
        AkProtocolAsyncIoDestroy(&ack_context->AsyncIo);
        AkProtocolMessageRelease(&ack_context->RequestBuffer);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    ack_context->RangeCapacity = max_ranges;
    return AK_STATUS_SUCCESS;
}

static void AkDiskResetWriteAckFlushPayload(
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    if (ack_context == NULL) {
        return;
    }

    ack_context->RangeCount = 0u;
    ack_context->HasPayload = FALSE;
    ack_context->RetryTick = 0u;
}

static void AkDiskDestroyWriteAckFlushContext(
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    if (ack_context == NULL) {
        return;
    }

    AkFree(ack_context->Ranges);
    ack_context->Ranges = NULL;
    ack_context->RangeCapacity = 0u;
    AkProtocolAsyncIoDestroy(&ack_context->AsyncIo);
    AkProtocolMessageRelease(&ack_context->RequestBuffer);
}

/* 临时测量辅助：读路径分层计时用，见 docs/tmp/todo-memory-disk-io-latency.md。 */
static UINT64 AkDiskProbeTicks(VOID)
{
    LARGE_INTEGER value;

    QueryPerformanceCounter(&value);
    return (UINT64)value.QuadPart;
}

/* 临时测量辅助：把 QPC 计数换算成微秒用，读路径计时专属。 */
static UINT64 AkDiskProbeTicksPerSecond(VOID)
{
    static volatile LONG initialized = 0;
    static UINT64 ticks_per_second = 0ull;
    LARGE_INTEGER value;

    if (initialized == 0) {
        if (QueryPerformanceFrequency(&value)) {
            ticks_per_second = (UINT64)value.QuadPart;
        }
        initialized = 1;
    }

    return ticks_per_second != 0ull ? ticks_per_second : 1ull;
}

static void AkDiskRecordReadSlotPost(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadSlotPosts += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordReadSlotCompletion(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadSlotCompletions += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordReadAckCommand(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadAckCommands += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordWriteSlotPost(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteSlotPosts += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordWriteSlotCompletion(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteSlotCompletions += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordWriteAckFlush(
    AK_DISK* disk,
    UINT32 range_count)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteAckFlushes += 1ull;
    disk->Stats.WriteAckRanges += (UINT64)range_count;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordWriteAckRangeFailures(
    AK_DISK* disk,
    UINT32 failure_count)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteAckRangeFailures += (UINT64)failure_count;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordFinalWriteCommitted(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.FinalWriteCommitted += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordFinalWriteRejected(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.FinalWriteRejected += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordCommandFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Session->Lock);
    disk->Session->Stats.CommandFailures += 1ull;
    disk->Session->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Session->Lock);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskRecordProtocolFailure(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Session->Lock);
    disk->Session->Stats.ProtocolFailures += 1ull;
    disk->Session->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Session->Lock);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateBroken;
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static UINT32 AkDiskCeilDivU32(
    UINT32 value,
    UINT32 divisor)
{
    return (UINT32)(((UINT64)value + (UINT64)divisor - 1ull) / (UINT64)divisor);
}

static AK_STATUS AkDiskValidateParams(
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops)
{
    if ((params == NULL) || (disk_ops == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((params->SectorSize == 0u) || (params->DiskSizeBytes == 0ull) ||
        ((params->DiskSizeBytes % params->SectorSize) != 0ull)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->QueueDepth == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->WriteSlotBytes == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((params->ReadSplitBytes != 0u) &&
        ((params->ReadSplitBytes < params->SectorSize) ||
         ((params->ReadSplitBytes % params->SectorSize) != 0u))) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((params->ReadWorkerCount == 0u) || (params->WriteWorkerCount == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* WaitForMultipleObjects 一次最多接受 MAXIMUM_WAIT_OBJECTS 个句柄，超出就直接
       WAIT_FAILED，worker 会把盘置为 broken。读 worker 把读槽和读 ACK 两组事件放在
       同一次等待里，所以每个 worker 的句柄数按槽位数的两倍算；写 worker 只等写槽事件。
       这里在建盘前就把越界的 queue_depth 与 worker 数组合拒掉，避免运行期才以
       WAIT_FAILED 的形式暴露。 */
    if ((AkDiskCeilDivU32(params->QueueDepth, params->ReadWorkerCount) * 2u) >
        (UINT32)MAXIMUM_WAIT_OBJECTS) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (AkDiskCeilDivU32(params->QueueDepth, params->WriteWorkerCount) >
        (UINT32)MAXIMUM_WAIT_OBJECTS) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->AckBatchMaxRanges == 0u) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if (params->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    if ((disk_ops->read_bytes == NULL) ||
        (disk_ops->stage_write == NULL) ||
        (disk_ops->on_event == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskInitializeState(
    AK_DISK* disk)
{
    disk->State.Lifecycle = AkStateInit;
    disk->State.TargetId = disk->Params.TargetId;
    disk->State.DiskRuntimeId = 0ull;
    disk->State.ReadWorkersRunning = FALSE;
    disk->State.WriteWorkersRunning = FALSE;
    disk->State.AckFlusherRunning = FALSE;
    disk->State.LastError = AK_STATUS_SUCCESS;
}

static void AkDiskSetLastError(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static AK_STATUS AkDiskPrepareNotifyDataChanged(
    AK_DISK* disk,
    AK_SESSION** out_session,
    UINT32* out_target_id)
{
    AK_SESSION* session;
    UINT32 target_id;
    AK_STATUS status;

    if ((disk == NULL) || (out_session == NULL) || (out_target_id == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    session = NULL;
    target_id = 0u;
    status = AK_STATUS_SUCCESS;

    AcquireSRWLockShared(&disk->Lock);
    if (disk->State.Lifecycle != AkStateRunning) {
        status = AK_STATUS_DEVICE_NOT_READY;
    } else {
        session = disk->Session;
        target_id = disk->Params.TargetId;
    }
    ReleaseSRWLockShared(&disk->Lock);

    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (!AkSessionIsDiskRegistered(session, disk)) {
        return AK_STATUS_NOT_FOUND;
    }

    *out_session = session;
    *out_target_id = target_id;
    return AK_STATUS_SUCCESS;
}

static UINT32 AkDiskComputeReadWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index)
{
    UINT32 worker_count;
    UINT32 base_count;
    UINT32 remainder;

    worker_count = (UINT32)disk->Params.ReadWorkerCount;
    if (worker_count == 0u) {
        return 0u;
    }

    base_count = disk->Params.QueueDepth / worker_count;
    remainder = disk->Params.QueueDepth % worker_count;
    if (worker_index < remainder) {
        base_count += 1u;
    }

    return base_count;
}

static AK_STATUS AkDiskAllocateWorkerArrays(
    AK_DISK* disk)
{
    size_t read_count;
    size_t write_count;

    read_count = (size_t)disk->Params.ReadWorkerCount;
    write_count = (size_t)disk->Params.WriteWorkerCount;

    disk->ReadWorkerThreads = (HANDLE*)AkAllocZero(read_count * sizeof(HANDLE));
    disk->ReadWorkerContexts = (AK_DISK_WORKER_CONTEXT*)AkAllocZero(
        read_count * sizeof(AK_DISK_WORKER_CONTEXT));
    disk->WriteWorkerThreads = (HANDLE*)AkAllocZero(write_count * sizeof(HANDLE));
    disk->WriteWorkerContexts = (AK_DISK_WORKER_CONTEXT*)AkAllocZero(
        write_count * sizeof(AK_DISK_WORKER_CONTEXT));

    if ((disk->ReadWorkerThreads == NULL) || (disk->ReadWorkerContexts == NULL) ||
        (disk->WriteWorkerThreads == NULL) || (disk->WriteWorkerContexts == NULL)) {
        AkDiskFreeWorkerArrays(disk);
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskFreeWorkerArrays(
    AK_DISK* disk)
{
    AkFree(disk->ReadWorkerThreads);
    AkFree(disk->ReadWorkerContexts);
    AkFree(disk->WriteWorkerThreads);
    AkFree(disk->WriteWorkerContexts);

    disk->ReadWorkerThreads = NULL;
    disk->ReadWorkerContexts = NULL;
    disk->WriteWorkerThreads = NULL;
    disk->WriteWorkerContexts = NULL;
}

static AK_STATUS AkDiskValidateReadSlotEvent(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record)
{
    UINT64 bytes_from_blocks;

    if ((event_record == NULL) || (event_record->EventId == 0ull)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    if (event_record->TargetId != disk->Params.TargetId) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    if ((event_record->DataLength != 0u) &&
        ((event_record->DataLength % disk->Params.SectorSize) != 0u)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    bytes_from_blocks =
        (UINT64)event_record->BlockCount * (UINT64)disk->Params.SectorSize;
    if ((event_record->BlockCount != 0u) &&
        (bytes_from_blocks != (UINT64)event_record->DataLength)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskResetReadSlotPendingState(
    AK_READ_SLOT_CONTEXT* slot_context)
{
    slot_context->AckPending = FALSE;
    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
    slot_context->IoStatus = AK_STATUS_SUCCESS;
    slot_context->DataLength = 0u;
}

static BYTE* AkDiskReadSlotPayload(
    AK_READ_SLOT_CONTEXT* slot_context)
{
    return slot_context->SlotBuffer + YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET;
}

static AK_STATUS AkDiskEnsureReadBufferCapacity(
    AK_READ_SLOT_CONTEXT* slot_context,
    UINT32 required_capacity)
{
    BYTE* new_buffer;
    UINT32 total_capacity;

    if (required_capacity <= slot_context->PayloadCapacity) {
        return AK_STATUS_SUCCESS;
    }

    if (required_capacity > (UINT32)(MAXDWORD - YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    total_capacity = YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET + required_capacity;
    new_buffer = (BYTE*)AkAllocZero(total_capacity);
    if (new_buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AkFree(slot_context->SlotBuffer);
    slot_context->SlotBuffer = new_buffer;
    slot_context->SlotBufferCapacity = total_capacity;
    slot_context->PayloadCapacity = required_capacity;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskCopyReadData(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record,
    BYTE* buffer,
    UINT32 buffer_capacity,
    UINT32* out_data_length)
{
    AK_READ_OP read_op;

    if ((event_record == NULL) || (buffer == NULL) || (out_data_length == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(&read_op, 0, sizeof(read_op));
    read_op.TargetId = disk->Params.TargetId;
    read_op.DiskRuntimeId = disk->State.DiskRuntimeId;
    read_op.EventId = event_record->EventId;
    read_op.Lba = event_record->Lba;
    read_op.OffsetBytes = event_record->Lba * (UINT64)disk->Params.SectorSize;
    read_op.BlockCount = event_record->BlockCount;
    read_op.DataLength = event_record->DataLength;
    read_op.Flags = 0u;

    if (event_record->DataLength > buffer_capacity) {
        *out_data_length = 0u;
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_data_length = event_record->DataLength;
    {
        AK_STATUS status;

        status = disk->DiskOps.read_bytes(
            disk->DiskCtx,
            &read_op,
            buffer,
            out_data_length);
        if ((status == AK_STATUS_SUCCESS) &&
            (*out_data_length != event_record->DataLength)) {
            *out_data_length = 0u;
            return AK_STATUS_UNSUCCESSFUL;
        }

        if (status != AK_STATUS_SUCCESS) {
            *out_data_length = 0u;
        }

        return status;
    }
}

static AK_STATUS AkDiskInitializeReadSlotContext(
    AK_READ_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;

    (void)memset(slot_context, 0, sizeof(*slot_context));

    /* 稳态用的是 ack+投槽合并命令，预热期的纯投槽命令复用同一块消息缓冲。 */
    status = AkProtocolMessageAllocate(
        YumeDiskCommandReadAckSlot,
        (ULONG)sizeof(YUMEDISK_READ_ACK_SLOT),
        (ULONG)sizeof(YUMEDISK_READ_ACK_SLOT),
        &slot_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&slot_context->RequestBuffer);
        return status;
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroyReadSlotContext(
    AK_READ_SLOT_CONTEXT* slot_context)
{
    AkProtocolAsyncIoDestroy(&slot_context->AsyncIo);
    AkProtocolMessageRelease(&slot_context->RequestBuffer);
}

static AK_STATUS AkDiskPostReadSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    UINT64 slot_id;

    slot_id = AkSessionAllocateTxId(disk->Session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    slot_context->SlotId = slot_id;
    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
    (void)memset(slot_context->SlotBuffer, 0, sizeof(slot_context->Event));

    status = AkProtocolPreparePostReadSlot(
        &slot_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        slot_id);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        return status;
    }

    AkDiskRecordReadSlotPost(disk);
    status = AkProtocolAsyncIoBegin(
        control_file,
        slot_context->RequestBuffer.Message,
        slot_context->RequestBuffer.Size,
        slot_context->SlotBuffer,
        (DWORD)slot_context->SlotBufferCapacity,
        &slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        if (AkDiskIsRecoverableSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    slot_context->PostTick = AkDiskProbeTicks();
    slot_context->Active = TRUE;
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

/* 一笔读的收尾和该槽的下一次投递合成一次调用：载荷已经在 SlotBuffer 里，
   驱动先按 EventId 结算这笔读，再用同一个 SRB 把槽挂回队列。 */
static AK_STATUS AkDiskIssueReadAckSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    UINT64 slot_id;
    YUMEDISK_READ_ACK ack;

    slot_id = AkSessionAllocateTxId(disk->Session);
    if (slot_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    slot_context->SlotId = slot_id;

    ack.EventId = slot_context->Event.EventId;
    ack.IoStatus = slot_context->IoStatus;
    ack.DataLength = slot_context->DataLength;
    ack.KernelVa = 0ull;

    status = AkProtocolPrepareReadAckSlot(
        &slot_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        slot_id,
        &ack);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        return status;
    }

    (void)memset(&slot_context->Event, 0, sizeof(slot_context->Event));
    (void)memset(slot_context->SlotBuffer, 0, sizeof(slot_context->Event));

    status = AkProtocolAsyncIoBegin(
        control_file,
        slot_context->RequestBuffer.Message,
        slot_context->RequestBuffer.Size,
        slot_context->SlotBuffer,
        (DWORD)slot_context->SlotBufferCapacity,
        &slot_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->SlotId = 0ull;
        if (AkDiskIsRecoverableSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    AkDiskRecordReadSlotPost(disk);
    AkDiskRecordReadAckCommand(disk);
    slot_context->PostTick = AkDiskProbeTicks();
    slot_context->Active = TRUE;
    slot_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskHandleReadSlotCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_READ_SLOT_CONTEXT* slot_context)
{
    AK_STATUS status;
    DWORD bytes_transferred;

    slot_context->Active = FALSE;
    slot_context->SlotId = 0ull;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &slot_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            AkDiskResetReadSlotPendingState(slot_context);
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableSlotStatus(status)) {
            slot_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;

    slot_context->Event = *(PYUMEDISK_READ_SLOT_EVENT)slot_context->SlotBuffer;

    status = AkDiskValidateReadSlotEvent(disk, &slot_context->Event);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordProtocolFailure(disk, status);
        AkDiskResetReadSlotPendingState(slot_context);
        return AK_STATUS_SUCCESS;
    }

    status = AkDiskEnsureReadBufferCapacity(
        slot_context,
        slot_context->Event.DataLength);
    if (status != AK_STATUS_SUCCESS) {
        slot_context->IoStatus = status;
        slot_context->DataLength = 0u;
        slot_context->AckPending = TRUE;
        slot_context->RetryTick = 0u;
        AkDiskRecordReadSlotCompletion(disk);
        return AK_STATUS_SUCCESS;
    }

    status = AkDiskCopyReadData(
        disk,
        &slot_context->Event,
        AkDiskReadSlotPayload(slot_context),
        slot_context->PayloadCapacity,
        &slot_context->DataLength);
    slot_context->IoStatus = status;
    slot_context->AckPending = TRUE;
    slot_context->RetryTick = 0u;

    AkDiskRecordReadSlotCompletion(disk);
    return AK_STATUS_SUCCESS;
}

/* 投出所有该动的槽：没有待 ack 载荷的走纯投槽，有待 ack 载荷的走 ack+投槽合并命令。
   前一笔读的结果跟着合并命令一起交出去，所以槽在这里不会被提前放回队列。 */
static AK_STATUS AkDiskIssueReadyReadSlots(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    for (index = 0u; index < slot_count; ++index) {
        AK_READ_SLOT_CONTEXT* slot_context;
        AK_STATUS status;

        slot_context = &slot_contexts[index];
        if (slot_context->Active || !AkDiskIsRetryReady(slot_context->RetryTick)) {
            continue;
        }

        if (slot_context->AckPending) {
            status = AkDiskIssueReadAckSlotAsync(disk, control_file, session_id, slot_context);
        } else {
            status = AkDiskPostReadSlotAsync(disk, control_file, session_id, slot_context);
        }
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskDrainCompletedReadPlane(
    AK_DISK* disk,
    HANDLE control_file,
    AK_READ_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count,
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

        for (index = 0u; index < slot_count; ++index) {
            AK_READ_SLOT_CONTEXT* slot_context;
            AK_STATUS completion_status;

            slot_context = &slot_contexts[index];
            if (!slot_context->Active) {
                continue;
            }

            if (WaitForSingleObject(slot_context->AsyncIo.Overlapped.hEvent, 0u) != WAIT_OBJECT_0) {
                continue;
            }

            completion_status = AkDiskHandleReadSlotCompletion(disk, control_file, slot_context);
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

static AK_STATUS AkDiskPostWriteSlotAsync(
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
    if (slot_context->SlotBuffer != NULL) {
        (void)memset(slot_context->SlotBuffer, 0, slot_context->SlotBufferCapacity);
    }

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

    status = AkDiskStageWriteSlot(disk, slot_header);
    range.EventId = slot_header->EventId;
    range.SeqBase = slot_header->Seq;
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

static AK_STATUS AkDiskApplyWriteAckResult(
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

static AK_STATUS AkDiskBeginWriteAckFlushAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    AK_STATUS status;

    status = AkProtocolPrepareWriteAckBatch(
        &ack_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        ack_context->Ranges,
        ack_context->RangeCount);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkProtocolAsyncIoBegin(
        control_file,
        ack_context->RequestBuffer.Message,
        ack_context->RequestBuffer.Size,
        ack_context->RequestBuffer.Message,
        ack_context->RequestBuffer.Size,
        &ack_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsRecoverableWriteAckStatus(status)) {
            ack_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    ack_context->Active = TRUE;
    ack_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskHandleWriteAckFlushCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    AK_STATUS status;
    DWORD bytes_transferred;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_WRITE_ACK_BATCH_RESULT result;
    UINT32 failure_count;
    UINT32 failure_index;
    UINT32 range_index;

    ack_context->Active = FALSE;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &ack_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            AkDiskResetWriteAckFlushPayload(ack_context);
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableWriteAckStatus(status)) {
            ack_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;
    message = ack_context->RequestBuffer.Message;
    if (message->Header.Status != AK_STATUS_SUCCESS) {
        status = message->Header.Status;
        if (AkDiskIsRecoverableWriteAckStatus(status)) {
            ack_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    failure_count = 0u;
    if (message->Header.PayloadLength != 0u) {
        if (message->Header.PayloadLength < (ULONG)YUMEDISK_WRITE_ACK_BATCH_RESULT_BASE_SIZE) {
            return AK_STATUS_INVALID_PARAMETER;
        }

        result = (PYUMEDISK_WRITE_ACK_BATCH_RESULT)message->Payload;
        if ((ULONG)result->FailureCount >
            ((message->Header.PayloadLength - (ULONG)YUMEDISK_WRITE_ACK_BATCH_RESULT_BASE_SIZE) /
             (ULONG)sizeof(YUMEDISK_WRITE_ACK_FAILURE))) {
            return AK_STATUS_INVALID_PARAMETER;
        }

        failure_count = result->FailureCount;
    }

    for (range_index = 0u; range_index < ack_context->RangeCount; ++range_index) {
        AK_STATUS range_status;
        BOOLEAN failed;

        range_status = ack_context->Ranges[range_index].IoStatus;
        failed = FALSE;

        if (failure_count != 0u) {
            result = (PYUMEDISK_WRITE_ACK_BATCH_RESULT)message->Payload;
            for (failure_index = 0u; failure_index < failure_count; ++failure_index) {
                if (result->Failures[failure_index].RangeIndex == range_index) {
                    range_status = result->Failures[failure_index].Status;
                    failed = TRUE;
                    break;
                }
            }
        }

        status = AkDiskApplyWriteAckResult(disk, &ack_context->Ranges[range_index], range_status);
        if (status != AK_STATUS_SUCCESS) {
            return status;
        }

        (void)failed;
    }

    if (failure_count != 0u) {
        AkDiskRecordWriteAckRangeFailures(disk, failure_count);
    }
    AkDiskRecordWriteAckFlush(disk, ack_context->RangeCount);
    AkDiskResetWriteAckFlushPayload(ack_context);
    return AK_STATUS_SUCCESS;
}

static void AkDiskCancelActiveWriteSlots(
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

static void AkDiskCancelActiveWriteAckFlush(
    HANDLE control_file,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    if ((ack_context != NULL) && ack_context->Active) {
        (void)CancelIoEx(control_file, &ack_context->AsyncIo.Overlapped);
    }
}

static void AkDiskCloseWriteContexts(
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    if (slot_contexts == NULL) {
        return;
    }

    for (index = 0u; index < slot_count; ++index) {
        AkDiskDestroyWriteSlotContext(&slot_contexts[index]);
    }
}

static AK_STATUS AkDiskDrainCompletedWritePlane(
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

static DWORD WINAPI AkDiskWriteWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    AK_WRITE_SLOT_CONTEXT* slot_contexts;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 index;
    UINT32 slot_capacity;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    HANDLE* wait_handles;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL) || (worker->SlotCount == 0u)) {
        return 0u;
    }

    disk = worker->Disk;
    slot_contexts = NULL;
    wait_handles = NULL;
    slot_capacity = (UINT32)(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + disk->Params.WriteSlotBytes);
    shutting_down = FALSE;
    cancel_issued = FALSE;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    slot_contexts = (AK_WRITE_SLOT_CONTEXT*)AkAllocZero(
        (size_t)worker->SlotCount * sizeof(AK_WRITE_SLOT_CONTEXT));
    wait_handles = (HANDLE*)AkAllocZero((size_t)worker->SlotCount * sizeof(HANDLE));
    if ((slot_contexts == NULL) || (wait_handles == NULL)) {
        AkDiskRecordCommandFailure(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskSetBroken(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskCloseWriteContexts(slot_contexts, worker->SlotCount);
        AkFree(slot_contexts);
        AkFree(wait_handles);
        return 0u;
    }

    for (index = 0u; index < worker->SlotCount; ++index) {
        status = AkDiskInitializeWriteSlotContext(&slot_contexts[index], slot_capacity);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            AkDiskCloseWriteContexts(slot_contexts, worker->SlotCount);
            AkFree(slot_contexts);
            AkFree(wait_handles);
            return 0u;
        }
    }

    /* 常驻写 worker，每轮批量推进一次当前可见工作：
       投出可用写槽 -> 收割已完成的写槽。
       只要本轮收割到任何完成，就立即开始下一轮，不进入等待；只有确认没有新完成时才
       阻塞等待下一个完成事件。否则刚空出来的写槽要等到下一次完成事件到达才被重新投出，
       在途请求数会在每个等待周期里少一份，队列深度越高这个缺口越明显。 */
    for (;;) {
        UINT32 wait_count;
        DWORD wait_status;
        BOOLEAN drained;

        wait_count = 0u;
        drained = FALSE;

        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            for (index = 0u; index < worker->SlotCount; ++index) {
                if (slot_contexts[index].Active ||
                    !AkDiskIsRetryReady(slot_contexts[index].RetryTick)) {
                    continue;
                }

                status = AkDiskPostWriteSlotAsync(
                    disk,
                    control_file,
                    session_id,
                    &slot_contexts[index]);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                    break;
                }
            }
        } else {
            shutting_down = TRUE;
            if (!cancel_issued) {
                AkDiskCancelActiveWriteSlots(
                    disk,
                    control_file,
                    session_id,
                    slot_contexts,
                    worker->SlotCount);
                cancel_issued = TRUE;
            }
        }

        status = AkDiskDrainCompletedWritePlane(
            disk,
            control_file,
            slot_contexts,
            worker->SlotCount,
            NULL,
            &drained);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }

        if (drained && !shutting_down) {
            continue;
        }

        for (index = 0u; index < worker->SlotCount; ++index) {
            if (slot_contexts[index].Active) {
                wait_handles[wait_count] = slot_contexts[index].AsyncIo.Overlapped.hEvent;
                wait_count += 1u;
            }
        }

        if (shutting_down && (wait_count == 0u)) {
            break;
        }

        if (wait_count == 0u) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
            continue;
        }

        wait_status = WaitForMultipleObjects(
            wait_count,
            wait_handles,
            FALSE,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if ((wait_status == WAIT_TIMEOUT) ||
            (wait_status < (WAIT_OBJECT_0 + wait_count))) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    AkDiskCloseWriteContexts(slot_contexts, worker->SlotCount);
    AkFree(slot_contexts);
    AkFree(wait_handles);
    return 0u;
}

static DWORD WINAPI AkDiskWriteAckFlusherThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_WRITE_ACK_FLUSH_CONTEXT ack_context;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    DWORD wait_status;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    (void)memset(&ack_context, 0, sizeof(ack_context));
    shutting_down = FALSE;
    cancel_issued = FALSE;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    status = AkDiskInitializeWriteAckFlushContext(&ack_context, disk->Params.AckBatchMaxRanges);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    for (;;) {
        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            if (!ack_context.Active &&
                !ack_context.HasPayload &&
                AkDiskIsRetryReady(ack_context.RetryTick) &&
                (AkDiskQueryPendingWriteAckCount(disk) != 0u)) {
                ack_context.RangeCount = AkDiskStealWriteAckRanges(
                    disk,
                    ack_context.Ranges,
                    ack_context.RangeCapacity);
                ack_context.HasPayload = (BOOLEAN)(ack_context.RangeCount != 0u);
            }

            if (ack_context.HasPayload &&
                !ack_context.Active &&
                AkDiskIsRetryReady(ack_context.RetryTick)) {
                status = AkDiskBeginWriteAckFlushAsync(disk, control_file, session_id, &ack_context);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                }
            }
        } else {
            shutting_down = TRUE;
            if (!ack_context.Active) {
                AkDiskResetWriteAckFlushPayload(&ack_context);
            }
            if (!cancel_issued) {
                AkDiskClearPendingWriteAcks(disk);
                AkDiskCancelActiveWriteAckFlush(control_file, &ack_context);
                cancel_issued = TRUE;
            }
        }

        status = AkDiskDrainCompletedWritePlane(
            disk,
            control_file,
            NULL,
            0u,
            &ack_context,
            NULL);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }

        if (shutting_down && !ack_context.Active) {
            break;
        }

        if (!ack_context.Active) {
            HANDLE wait_handle;

            wait_handle = disk->WriteAckWakeEvent;
            if (wait_handle == NULL) {
                Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
                continue;
            }

            wait_status = WaitForSingleObject(wait_handle, AK_DISK_SLOT_ENGINE_POLL_MS);
            if ((wait_status == WAIT_OBJECT_0) || (wait_status == WAIT_TIMEOUT)) {
                continue;
            }

            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
            continue;
        }

        wait_status = WaitForSingleObject(
            ack_context.AsyncIo.Overlapped.hEvent,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if ((wait_status == WAIT_TIMEOUT) || (wait_status == WAIT_OBJECT_0)) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    AkDiskClearPendingWriteAcks(disk);
    AkDiskDestroyWriteAckFlushContext(&ack_context);
    return 0u;
}

static void AkDiskCancelActiveReadSlots(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    for (index = 0u; index < slot_count; ++index) {
        AK_READ_SLOT_CONTEXT* slot_context;

        slot_context = &slot_contexts[index];
        if (slot_context->Active && (slot_context->SlotId != 0ull)) {
            (void)AkProtocolCancelSlot(
                control_file,
                session_id,
                disk->Params.TargetId,
                YumeDiskSlotTypeRead,
                slot_context->SlotId);
        }
    }
}

static void AkDiskCloseReadContexts(
    AK_READ_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count)
{
    UINT32 index;

    if (slot_contexts != NULL) {
        for (index = 0u; index < slot_count; ++index) {
            AkFree(slot_contexts[index].SlotBuffer);
            slot_contexts[index].SlotBuffer = NULL;
            slot_contexts[index].SlotBufferCapacity = 0u;
            slot_contexts[index].PayloadCapacity = 0u;
            AkDiskDestroyReadSlotContext(&slot_contexts[index]);
        }
    }
}

static DWORD WINAPI AkDiskReadWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    AK_READ_SLOT_CONTEXT* slot_contexts;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    UINT32 index;
    BOOLEAN shutting_down;
    BOOLEAN cancel_issued;
    HANDLE* wait_handles;
    /* 临时测量累加器：读路径分层计时用，见 docs/tmp/todo-memory-disk-io-latency.md。 */
    UINT64 probe_loop_start;
    UINT64 probe_issue_ticks;
    UINT64 probe_drain_ticks;
    UINT64 probe_wait_ticks;
    UINT64 probe_wait_event_ticks;
    UINT64 probe_roundtrip_ticks;
    UINT32 probe_served;
    UINT32 probe_served_fast;
    UINT32 probe_served_slow;
    UINT32 probe_drain_calls;
    UINT32 probe_max_batch;
    UINT32 probe_wait_timeouts;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL) || (worker->SlotCount == 0u)) {
        return 0u;
    }

    disk = worker->Disk;
    slot_contexts = NULL;
    wait_handles = NULL;
    shutting_down = FALSE;
    cancel_issued = FALSE;
    probe_loop_start = 0ull;
    probe_issue_ticks = 0ull;
    probe_drain_ticks = 0ull;
    probe_wait_ticks = 0ull;
    probe_wait_event_ticks = 0ull;
    probe_roundtrip_ticks = 0ull;
    probe_served = 0u;
    probe_served_fast = 0u;
    probe_served_slow = 0u;
    probe_drain_calls = 0u;
    probe_max_batch = 0u;
    probe_wait_timeouts = 0u;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    slot_contexts = (AK_READ_SLOT_CONTEXT*)AkAllocZero(
        (size_t)worker->SlotCount * sizeof(AK_READ_SLOT_CONTEXT));
    wait_handles = (HANDLE*)AkAllocZero((size_t)worker->SlotCount * sizeof(HANDLE));
    if ((slot_contexts == NULL) || (wait_handles == NULL)) {
        AkDiskRecordCommandFailure(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskSetBroken(disk, AK_STATUS_INSUFFICIENT_RESOURCES);
        AkDiskCloseReadContexts(slot_contexts, worker->SlotCount);
        AkFree(slot_contexts);
        AkFree(wait_handles);
        return 0u;
    }

    for (index = 0u; index < worker->SlotCount; ++index) {
        status = AkDiskInitializeReadSlotContext(&slot_contexts[index]);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            AkDiskCloseReadContexts(slot_contexts, worker->SlotCount);
            AkFree(slot_contexts);
            AkFree(wait_handles);
            return 0u;
        }

        slot_contexts[index].PayloadCapacity =
            disk->Params.ReadSplitBytes != 0u ? disk->Params.ReadSplitBytes : disk->Params.SectorSize;
        slot_contexts[index].SlotBufferCapacity =
            YUMEDISK_READ_ACK_SLOT_PAYLOAD_OFFSET + slot_contexts[index].PayloadCapacity;
        slot_contexts[index].SlotBuffer =
            (BYTE*)AkAllocZero(slot_contexts[index].SlotBufferCapacity);
        if (slot_contexts[index].SlotBuffer == NULL) {
            status = AK_STATUS_INSUFFICIENT_RESOURCES;
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            AkDiskCloseReadContexts(slot_contexts, worker->SlotCount);
            AkFree(slot_contexts);
            AkFree(wait_handles);
            return 0u;
        }
    }

    /* 常驻读 worker，每轮推进一次当前可见工作：
       投出该动的槽 -> 收割已完成的读事件并备好载荷。收割到任何完成就立即再走一轮，
       那一轮会把「ack + 重新投槽」合并成一次调用发出去，不进入等待；只有确认没有
       新完成时才阻塞等待下一个完成事件。
       合并调用的完成就是下一个读事件，所以一笔读在应用侧只有一次往返。 */
    for (;;) {
        UINT32 wait_count;
        DWORD wait_status;
        BOOLEAN drained;
        UINT64 probe_block_start;

        drained = FALSE;

        if (probe_loop_start == 0ull) {
            probe_loop_start = AkDiskProbeTicks();
        }
        probe_block_start = AkDiskProbeTicks();

        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            status = AkDiskIssueReadyReadSlots(
                disk,
                control_file,
                session_id,
                slot_contexts,
                worker->SlotCount);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        } else {
            shutting_down = TRUE;

            for (index = 0u; index < worker->SlotCount; ++index) {
                if (!slot_contexts[index].Active) {
                    AkDiskResetReadSlotPendingState(&slot_contexts[index]);
                }
            }

            if (!cancel_issued) {
                AkDiskCancelActiveReadSlots(
                    disk,
                    control_file,
                    session_id,
                    slot_contexts,
                    worker->SlotCount);
                cancel_issued = TRUE;
            }
        }
        probe_issue_ticks += AkDiskProbeTicks() - probe_block_start;

        probe_block_start = AkDiskProbeTicks();
        status = AkDiskDrainCompletedReadPlane(
            disk,
            control_file,
            slot_contexts,
            worker->SlotCount,
            &drained);
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }

        {
            UINT64 probe_now;
            UINT32 probe_slot_index;
            UINT32 probe_batch;

            probe_now = AkDiskProbeTicks();
            probe_batch = 0u;
            for (probe_slot_index = 0u; probe_slot_index < worker->SlotCount; ++probe_slot_index) {
                if (slot_contexts[probe_slot_index].AckPending &&
                    (slot_contexts[probe_slot_index].PostTick != 0ull)) {
                    UINT64 probe_delta;

                    probe_delta = probe_now - slot_contexts[probe_slot_index].PostTick;
                    slot_contexts[probe_slot_index].PostTick = 0ull;
                    probe_served += 1u;
                    probe_batch += 1u;
                    /* 投槽到完成的区间里，槽在驱动侧空等的部分单独计，不混进单笔
                       读的往返均值。 */
                    if (probe_delta < (50ull * 1000ull * (AkDiskProbeTicksPerSecond() / 1000000ull))) {
                        probe_roundtrip_ticks += probe_delta;
                        probe_served_fast += 1u;
                    } else {
                        probe_served_slow += 1u;
                    }
                }
            }
            if (probe_batch > probe_max_batch) {
                probe_max_batch = probe_batch;
            }
        }
        probe_drain_calls += 1u;
        probe_drain_ticks += AkDiskProbeTicks() - probe_block_start;

        if (drained && !shutting_down) {
            continue;
        }

        probe_block_start = AkDiskProbeTicks();
        wait_count = 0u;
        for (index = 0u; index < worker->SlotCount; ++index) {
            if (slot_contexts[index].Active) {
                wait_handles[wait_count] = slot_contexts[index].AsyncIo.Overlapped.hEvent;
                wait_count += 1u;
            }
        }

        if (shutting_down && (wait_count == 0u)) {
            probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;
            break;
        }

        if (wait_count == 0u) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
            probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;
            continue;
        }

        wait_status = WaitForMultipleObjects(
            wait_count,
            wait_handles,
            FALSE,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if (wait_status == WAIT_TIMEOUT) {
            probe_wait_ticks += AkDiskProbeTicks() - probe_block_start;
            probe_wait_timeouts += 1u;
        } else {
            probe_wait_event_ticks += AkDiskProbeTicks() - probe_block_start;
        }
        if ((wait_status == WAIT_TIMEOUT) ||
            (wait_status < (WAIT_OBJECT_0 + wait_count))) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    {
        double probe_scale;

        probe_scale = 1000000.0 / (double)AkDiskProbeTicksPerSecond();
        fprintf(stderr,
            "AKPROBE read worker=%u slots=%u served=%u fast=%u slow=%u drains=%u "
            "maxbatch=%u timeouts=%u issue_us=%.0f drain_us=%.0f "
            "wait_idle_us=%.0f wait_event_us=%.0f rt_avg_us=%.1f wall_us=%.0f\n",
            worker->WorkerIndex,
            worker->SlotCount,
            probe_served,
            probe_served_fast,
            probe_served_slow,
            probe_drain_calls,
            probe_max_batch,
            probe_wait_timeouts,
            (double)probe_issue_ticks * probe_scale,
            (double)probe_drain_ticks * probe_scale,
            (double)probe_wait_ticks * probe_scale,
            (double)probe_wait_event_ticks * probe_scale,
            probe_served_fast != 0u
                ? ((double)probe_roundtrip_ticks * probe_scale) / (double)probe_served_fast
                : 0.0,
            probe_loop_start != 0ull
                ? (double)(AkDiskProbeTicks() - probe_loop_start) * probe_scale
                : 0.0);
        fflush(stderr);
    }

    AkDiskCloseReadContexts(slot_contexts, worker->SlotCount);
    AkFree(slot_contexts);
    AkFree(wait_handles);
    return 0u;
}

static DWORD WINAPI AkDiskEventWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_EVENT_SLOT_CONTEXT slot_context;
    BOOLEAN shutting_down;
    DWORD wait_status;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    (void)memset(&slot_context, 0, sizeof(slot_context));
    shutting_down = FALSE;

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    status = AkDiskInitializeEventSlotContext(&slot_context);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskSetBroken(disk, status);
        return 0u;
    }

    for (;;) {
        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            if (!slot_context.Active && AkDiskIsRetryReady(slot_context.RetryTick)) {
                status = AkDiskPostEventSlotAsync(
                    disk,
                    control_file,
                    session_id,
                    &slot_context);
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                }
            }
        } else {
            shutting_down = TRUE;
        }

        if (slot_context.Active &&
            (WaitForSingleObject(slot_context.AsyncIo.Overlapped.hEvent, 0u) == WAIT_OBJECT_0)) {
            status = AkDiskHandleEventSlotCompletion(disk, control_file, &slot_context);
            if (status != AK_STATUS_SUCCESS) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }

        if (shutting_down && !slot_context.Active) {
            break;
        }

        if (!slot_context.Active) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
            continue;
        }

        wait_status = WaitForSingleObject(
            slot_context.AsyncIo.Overlapped.hEvent,
            AK_DISK_SLOT_ENGINE_POLL_MS);
        if ((wait_status == WAIT_TIMEOUT) || (wait_status == WAIT_OBJECT_0)) {
            continue;
        }

        if (wait_status == WAIT_FAILED) {
            status = AkFromWin32Error(GetLastError());
            if (!shutting_down) {
                AkDiskRecordCommandFailure(disk, status);
                AkDiskSetBroken(disk, status);
                shutting_down = TRUE;
            }
        }
    }

    AkDiskDestroyEventSlotContext(&slot_context);
    return 0u;
}

static DWORD WINAPI AkDiskIdleWorkerThreadProc(
    LPVOID context)
{
    AK_DISK_WORKER_CONTEXT* worker;
    AK_DISK* disk;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    if (disk->StopEvent != NULL) {
        (void)WaitForSingleObject(disk->StopEvent, INFINITE);
    }

    return 0u;
}

static AK_STATUS AkDiskStartWorkerArray(
    AK_DISK* disk,
    HANDLE* threads,
    AK_DISK_WORKER_CONTEXT* contexts,
    UINT32 worker_count,
    UINT32 worker_kind)
{
    UINT32 index;

    for (index = 0u; index < worker_count; ++index) {
        LPTHREAD_START_ROUTINE thread_proc;

        contexts[index].Disk = disk;
        contexts[index].WorkerIndex = index;
        contexts[index].WorkerKind = worker_kind;
        contexts[index].SlotCount = 0u;

        thread_proc = AkDiskIdleWorkerThreadProc;
        if (worker_kind == AK_DISK_WORKER_KIND_READ) {
            contexts[index].SlotCount = AkDiskComputeReadWorkerSlotCount(disk, index);
            if (contexts[index].SlotCount == 0u) {
                threads[index] = NULL;
                continue;
            }

            thread_proc = AkDiskReadWorkerThreadProc;
        } else if (worker_kind == AK_DISK_WORKER_KIND_WRITE) {
            contexts[index].SlotCount = AkDiskComputeWriteWorkerSlotCount(disk, index);
            if (contexts[index].SlotCount == 0u) {
                threads[index] = NULL;
                continue;
            }

            thread_proc = AkDiskWriteWorkerThreadProc;
        }

        threads[index] = CreateThread(
            NULL,
            0u,
            thread_proc,
            &contexts[index],
            0u,
            NULL);
        if (threads[index] == NULL) {
            return AkFromWin32Error(GetLastError());
        }
    }

    return AK_STATUS_SUCCESS;
}

static AK_STATUS AkDiskStartEventWorker(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    disk->EventWorkerContext.Disk = disk;
    disk->EventWorkerContext.WorkerIndex = 0u;
    disk->EventWorkerContext.WorkerKind = AK_DISK_WORKER_KIND_EVENT;
    disk->EventWorkerContext.SlotCount = 1u;
    disk->EventWorkerThread = CreateThread(
        NULL,
        0u,
        AkDiskEventWorkerThreadProc,
        &disk->EventWorkerContext,
        0u,
        NULL);
    if (disk->EventWorkerThread == NULL) {
        return AkFromWin32Error(GetLastError());
    }

    return AK_STATUS_SUCCESS;
}

static void AkDiskJoinWorkerArray(
    HANDLE* threads,
    UINT32 worker_count)
{
    UINT32 index;

    if (threads == NULL) {
        return;
    }

    for (index = 0u; index < worker_count; ++index) {
        if (threads[index] != NULL) {
            (void)WaitForSingleObject(threads[index], INFINITE);
            CloseHandle(threads[index]);
            threads[index] = NULL;
        }
    }
}

static AK_STATUS AkDiskStartWorkers(
    AK_DISK* disk)
{
    AK_STATUS status;

    status = AkDiskAllocateWorkerArrays(disk);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkDiskStartWorkerArray(
        disk,
        disk->ReadWorkerThreads,
        disk->ReadWorkerContexts,
        disk->Params.ReadWorkerCount,
        AK_DISK_WORKER_KIND_READ);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskStopWorkers(disk);
        return status;
    }

    status = AkDiskStartWorkerArray(
        disk,
        disk->WriteWorkerThreads,
        disk->WriteWorkerContexts,
        disk->Params.WriteWorkerCount,
        AK_DISK_WORKER_KIND_WRITE);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskStopWorkers(disk);
        return status;
    }

    disk->WriteAckWakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (disk->WriteAckWakeEvent == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkDiskStopWorkers(disk);
        return status;
    }

    disk->AckFlusherContext.Disk = disk;
    disk->AckFlusherContext.WorkerIndex = 0u;
    disk->AckFlusherContext.WorkerKind = AK_DISK_WORKER_KIND_ACK;
    disk->AckFlusherContext.SlotCount = 0u;
    disk->AckFlusherThread = CreateThread(
        NULL,
        0u,
        AkDiskWriteAckFlusherThreadProc,
        &disk->AckFlusherContext,
        0u,
        NULL);
    if (disk->AckFlusherThread == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkDiskStopWorkers(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.ReadWorkersRunning = TRUE;
    disk->State.WriteWorkersRunning = TRUE;
    disk->State.AckFlusherRunning = TRUE;
    ReleaseSRWLockExclusive(&disk->Lock);

    return AK_STATUS_SUCCESS;
}

static void AkDiskSignalWorkerStop(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    if (disk->StopEvent != NULL) {
        SetEvent(disk->StopEvent);
    }
    if (disk->WriteAckWakeEvent != NULL) {
        SetEvent(disk->WriteAckWakeEvent);
    }
}

static void AkDiskStopWorkers(
    AK_DISK* disk)
{
    AkDiskSignalWorkerStop(disk);

    AkDiskJoinWorkerArray(disk->ReadWorkerThreads, disk->Params.ReadWorkerCount);
    AkDiskJoinWorkerArray(disk->WriteWorkerThreads, disk->Params.WriteWorkerCount);

    if (disk->AckFlusherThread != NULL) {
        (void)WaitForSingleObject(disk->AckFlusherThread, INFINITE);
        CloseHandle(disk->AckFlusherThread);
        disk->AckFlusherThread = NULL;
    }

    if (disk->EventWorkerThread != NULL) {
        (void)WaitForSingleObject(disk->EventWorkerThread, INFINITE);
        CloseHandle(disk->EventWorkerThread);
        disk->EventWorkerThread = NULL;
    }

    if (disk->WriteAckWakeEvent != NULL) {
        CloseHandle(disk->WriteAckWakeEvent);
        disk->WriteAckWakeEvent = NULL;
    }

    AkDiskFreeWorkerArrays(disk);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.ReadWorkersRunning = FALSE;
    disk->State.WriteWorkersRunning = FALSE;
    disk->State.AckFlusherRunning = FALSE;
    ReleaseSRWLockExclusive(&disk->Lock);
}

static AK_STATUS AkDiskPrimeReadAvailability(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->PrimedReadSlotDepth = disk->Params.QueueDepth;
    ReleaseSRWLockExclusive(&disk->Lock);
    return AK_STATUS_SUCCESS;
}

static void AkDiskDestroy(
    AK_DISK* disk)
{
    AK_WRITE_EVENT_RECORD* active_events;
    AK_WRITE_EVENT_RECORD* finalized_events;

    if (disk == NULL) {
        return;
    }

    if (disk->RegisteredInSession && (disk->Session != NULL)) {
        AkSessionUnregisterDisk(disk->Session, disk);
    }

    AkDiskStopWorkers(disk);
    AkDiskClearPendingWriteAcks(disk);

    AcquireSRWLockExclusive(&disk->WriteTrackLock);
    active_events = disk->ActiveWriteEvents;
    finalized_events = disk->FinalizedWriteEventsHead;
    disk->ActiveWriteEvents = NULL;
    disk->FinalizedWriteEventsHead = NULL;
    disk->FinalizedWriteEventsTail = NULL;
    disk->FinalizedWriteEventCount = 0u;
    ReleaseSRWLockExclusive(&disk->WriteTrackLock);

    AkDiskFreeWriteEventList(active_events);
    AkDiskFreeWriteEventList(finalized_events);

    if (disk->StopEvent != NULL) {
        CloseHandle(disk->StopEvent);
        disk->StopEvent = NULL;
    }
    AkFree(disk);
}

void AkDiskDestroyDetached(
    AK_DISK* disk)
{
    AkDiskDestroy(disk);
}

static AK_STATUS AkDiskEmitLifecycleEvent(
    AK_DISK* disk,
    AK_RESPONSE_TYPE type,
    AK_STATUS status)
{
    AK_RESPONSE response_record;

    (void)memset(&response_record, 0, sizeof(response_record));
    response_record.Type = type;
    response_record.TargetId = disk->State.TargetId;
    response_record.DiskRuntimeId = disk->State.DiskRuntimeId;
    response_record.Status = status;
    return AkResponseQueuePush(disk->Session, &response_record);
}

AK_STATUS AkDiskCreate(
    AK_SESSION* session,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk)
{
    AK_DISK* disk;
    HANDLE control_file;
    UINT64 session_id;
    UINT64 runtime_id;
    AK_STATUS status;

    if (out_disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_disk = NULL;

    status = AkDiskValidateParams(params, disk_ops);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    if (session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    disk = (AK_DISK*)AkAllocZero(sizeof(*disk));
    if (disk == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    disk->Session = session;
    disk->Params = *params;
    disk->DiskOps = *disk_ops;
    disk->DiskCtx = disk_ctx;
    InitializeSRWLock(&disk->Lock);
    InitializeSRWLock(&disk->WriteAckLock);
    InitializeSRWLock(&disk->WriteTrackLock);
    AkDiskInitializeState(disk);

    disk->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (disk->StopEvent == NULL) {
        status = AkFromWin32Error(GetLastError());
        AkDiskDestroy(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateStarting;
    ReleaseSRWLockExclusive(&disk->Lock);

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkSessionRegisterDisk(session, disk, &runtime_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskDestroy(disk);
        return status;
    }

    (void)runtime_id;

    status = AkDiskStartWorkers(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskPrimeReadAvailability(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkProtocolCreateDisk(control_file, session_id, &disk->Params);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskStartEventWorker(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateRunning;
    disk->State.LastError = AK_STATUS_SUCCESS;
    ReleaseSRWLockExclusive(&disk->Lock);

    status = AkDiskEmitLifecycleEvent(disk, AkResponseDiskOnline, AK_STATUS_SUCCESS);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AcquireSRWLockExclusive(&disk->Lock);
        disk->State.Lifecycle = AkStateBroken;
        ReleaseSRWLockExclusive(&disk->Lock);
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        AkDiskStopWorkers(disk);
        AkSessionUnregisterDisk(session, disk);
        AkDiskDestroy(disk);
        return status;
    }

    *out_disk = disk;
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskRemove(AK_DISK* disk)
{
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_STATUS remove_status;
    BOOLEAN already_closed;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    already_closed = (BOOLEAN)((disk->State.Lifecycle == AkStateClosed) ||
                               (disk->State.Lifecycle == AkStateRemoving));
    if (!already_closed) {
        disk->State.Lifecycle = AkStateRemoving;
        disk->State.LastError = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    if (already_closed) {
        return AK_STATUS_SUCCESS;
    }

    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        control_file = NULL;
        session_id = 0ull;
    }

    AkDiskSignalWorkerStop(disk);

    remove_status = AK_STATUS_SUCCESS;
    if ((control_file != NULL) && (control_file != INVALID_HANDLE_VALUE) && (session_id != 0ull)) {
        remove_status = AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
    }

    AkDiskStopWorkers(disk);

    {
        /* 临时测量：向驱动要一次路径探针的 QPC 累加，见
           docs/tmp/todo-memory-disk-io-latency.md。 */
        AK_STATUS query_status;

        query_status = AK_STATUS_UNSUCCESSFUL;
        if ((control_file != NULL) && (control_file != INVALID_HANDLE_VALUE) &&
            (session_id != 0ull)) {
            YUMEDISK_DEBUG_STATE probe_state;

            query_status = AkProtocolQueryDebugState(control_file, session_id, &probe_state);
            if (query_status == AK_STATUS_SUCCESS) {
                double probe_scale;
                const YUMEDISK_PATH_PROBE* path_probe;

                probe_scale = 1000000.0 / (double)AkDiskProbeTicksPerSecond();
                path_probe = &probe_state.PathProbe;
                fprintf(stderr,
                    "AKPROBE path samples=%llu submit_q_us=%.2f irp_prep_us=%.2f "
                    "call_driver_us=%.2f completion_us=%.2f "
                    "ack_apply_us=%.2f ack_apply_n=%llu pair_us=%.2f pair_n=%llu "
                    "reject_read=%llu dup_read=%llu reject_write=%llu dup_write=%llu "
                    "raw=%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                    (unsigned long long)path_probe->Samples,
                    path_probe->Samples != 0u
                        ? ((double)path_probe->SubmitQueueTicks * probe_scale) /
                            (double)path_probe->Samples
                        : 0.0,
                    path_probe->Samples != 0u
                        ? ((double)path_probe->IrpPrepTicks * probe_scale) /
                            (double)path_probe->Samples
                        : 0.0,
                    path_probe->Samples != 0u
                        ? ((double)path_probe->CallDriverTicks * probe_scale) /
                            (double)path_probe->Samples
                        : 0.0,
                    path_probe->Samples != 0u
                        ? ((double)path_probe->CompletionTicks * probe_scale) /
                            (double)path_probe->Samples
                        : 0.0,
                    path_probe->AckApplySamples != 0u
                        ? ((double)path_probe->AckApplyTicks * probe_scale) /
                            (double)path_probe->AckApplySamples
                        : 0.0,
                    (unsigned long long)path_probe->AckApplySamples,
                    path_probe->PairSamples != 0u
                        ? ((double)path_probe->PairTicks * probe_scale) /
                            (double)path_probe->PairSamples
                        : 0.0,
                    (unsigned long long)path_probe->PairSamples,
                    (unsigned long long)probe_state.ReadCompletionsRejected,
                    (unsigned long long)probe_state.ReadDuplicated,
                    (unsigned long long)probe_state.WriteCompletionsRejected,
                    (unsigned long long)probe_state.WriteDuplicated,
                    (unsigned long long)path_probe->SubmitQueueTicks,
                    (unsigned long long)path_probe->IrpPrepTicks,
                    (unsigned long long)path_probe->CallDriverTicks,
                    (unsigned long long)path_probe->CompletionTicks,
                    (unsigned long long)path_probe->AckApplyTicks,
                    (unsigned long long)path_probe->PairTicks,
                    (unsigned long long)AkDiskProbeTicksPerSecond());
            }
        }

        fprintf(stderr,
            "AKPROBE path status query=%u\n",
            (unsigned)query_status);
        fflush(stderr);
    }

    if (remove_status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, remove_status);
    }

    status = AkDiskEmitLifecycleEvent(disk, AkResponseDiskRemoved, remove_status);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&disk->Lock);

    AkSessionUnregisterDisk(disk->Session, disk);
    AkDiskDestroy(disk);
    return remove_status;
}

AK_STATUS AkDiskDetach(AK_DISK* disk)
{
    BOOLEAN already_closed;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    already_closed = (BOOLEAN)(disk->State.Lifecycle == AkStateClosed);
    if (!already_closed) {
        disk->State.Lifecycle = AkStateRemoving;
        disk->State.LastError = AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    if (already_closed) {
        return AK_STATUS_SUCCESS;
    }

    AkDiskSignalWorkerStop(disk);
    AkDiskStopWorkers(disk);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    ReleaseSRWLockExclusive(&disk->Lock);

    AkSessionUnregisterDisk(disk->Session, disk);
    AkDiskDestroy(disk);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskNotifyDataChanged(
    AK_DISK* disk)
{
    AK_SESSION* session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS status;

    status = AkDiskPrepareNotifyDataChanged(disk, &session, &target_id);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        return status;
    }

    status = AkProtocolNotifyDataChanged(control_file, session_id, target_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        return status;
    }

    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskQueryState(
    AK_DISK* disk,
    AK_DISK_STATE* out_state)
{
    if ((disk == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&disk->Lock);
    *out_state = disk->State;
    ReleaseSRWLockShared(&disk->Lock);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskQueryStats(
    AK_DISK* disk,
    AK_DISK_STATS* out_stats)
{
    if ((disk == NULL) || (out_stats == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AcquireSRWLockShared(&disk->Lock);
    *out_stats = disk->Stats;
    ReleaseSRWLockShared(&disk->Lock);
    return AK_STATUS_SUCCESS;
}
