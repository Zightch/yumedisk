#include "disk/write/ack/ack.h"

#include "disk/state/state.h"
#include "disk/write/slot/slot.h"

typedef struct AK_WRITE_ACK_NODE {
    YUMEDISK_WRITE_ACK_RANGE Range;
    struct AK_WRITE_ACK_NODE* Next;
} AK_WRITE_ACK_NODE;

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

AK_STATUS AkDiskEnqueueWriteAckRange(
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

    return AK_STATUS_SUCCESS;
}

void AkDiskSignalWriteAckFlusher(
    AK_DISK* disk)
{
    if ((disk != NULL) && (disk->WriteAckWakeEvent != NULL)) {
        SetEvent(disk->WriteAckWakeEvent);
    }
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

void AkDiskClearPendingWriteAcks(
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

AK_STATUS AkDiskHandleWriteAckFlushCompletion(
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
static void AkDiskCancelActiveWriteAckFlush(
    HANDLE control_file,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context)
{
    if ((ack_context != NULL) && ack_context->Active) {
        (void)CancelIoEx(control_file, &ack_context->AsyncIo.Overlapped);
    }
}
DWORD WINAPI AkDiskWriteAckFlusherThreadProc(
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
    /* 临时测量：一批 ack 的条数与整条 IOCTL 往返，以及刷写线程的空闲占比。 */
    UINT64 probe_loop_start;
    UINT64 probe_flush_start;
    UINT64 probe_rt_ticks;
    UINT64 probe_max_rt_ticks;
    UINT64 probe_wait_ticks;
    UINT64 probe_steal_ticks;
    UINT64 probe_begin_ticks;
    UINT64 probe_drain_ticks;
    UINT64 probe_drain_active_ticks;
    UINT32 probe_batches;
    UINT32 probe_ranges;
    UINT32 probe_full_batches;

    worker = (AK_DISK_WORKER_CONTEXT*)context;
    if ((worker == NULL) || (worker->Disk == NULL)) {
        return 0u;
    }

    disk = worker->Disk;
    (void)memset(&ack_context, 0, sizeof(ack_context));
    shutting_down = FALSE;
    cancel_issued = FALSE;
    probe_loop_start = 0ull;
    probe_flush_start = 0ull;
    probe_rt_ticks = 0ull;
    probe_max_rt_ticks = 0ull;
    probe_wait_ticks = 0ull;
    probe_steal_ticks = 0ull;
    probe_begin_ticks = 0ull;
    probe_drain_ticks = 0ull;
    probe_drain_active_ticks = 0ull;
    probe_batches = 0u;
    probe_ranges = 0u;
    probe_full_batches = 0u;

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
        if (probe_loop_start == 0ull) {
            probe_loop_start = AkDiskProbeTicks();
        }

        if (!shutting_down && !AkDiskIsStopRequested(disk)) {
            if (!ack_context.Active &&
                !ack_context.HasPayload &&
                AkDiskIsRetryReady(ack_context.RetryTick) &&
                (AkDiskQueryPendingWriteAckCount(disk) != 0u)) {
                UINT64 probe_steal_start;

                UINT32 stolen;

                probe_steal_start = AkDiskProbeTicks();
                ack_context.RangeCount = 0u;
                do {
                    stolen = AkDiskStealWriteAckRanges(
                        disk,
                        ack_context.Ranges + ack_context.RangeCount,
                        ack_context.RangeCapacity - ack_context.RangeCount);
                    ack_context.RangeCount += stolen;
                } while ((stolen != 0u) &&
                         (ack_context.RangeCount < ack_context.RangeCapacity));
                probe_steal_ticks += AkDiskProbeTicks() - probe_steal_start;
                ack_context.HasPayload = (BOOLEAN)(ack_context.RangeCount != 0u);
                if (ack_context.RangeCount == ack_context.RangeCapacity) {
                    probe_full_batches += 1u;
                }
            }

            if (ack_context.HasPayload &&
                !ack_context.Active &&
                AkDiskIsRetryReady(ack_context.RetryTick)) {
                UINT64 probe_begin_start;

                probe_begin_start = AkDiskProbeTicks();
                status = AkDiskBeginWriteAckFlushAsync(disk, control_file, session_id, &ack_context);
                probe_begin_ticks += AkDiskProbeTicks() - probe_begin_start;
                if (status != AK_STATUS_SUCCESS) {
                    AkDiskRecordCommandFailure(disk, status);
                    AkDiskSetBroken(disk, status);
                    shutting_down = TRUE;
                } else if (ack_context.Active) {
                    probe_flush_start = AkDiskProbeTicks();
                    probe_batches += 1u;
                    probe_ranges += ack_context.RangeCount;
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

        {
            UINT64 probe_drain_start;
            BOOLEAN probe_was_active;

            probe_was_active = ack_context.Active;
            probe_drain_start = AkDiskProbeTicks();
            status = AK_STATUS_SUCCESS;
            if (ack_context.Active &&
                (WaitForSingleObject(ack_context.AsyncIo.Overlapped.hEvent, 0u) == WAIT_OBJECT_0)) {
                status = AkDiskHandleWriteAckFlushCompletion(disk, control_file, &ack_context);
            }
            probe_drain_ticks += AkDiskProbeTicks() - probe_drain_start;
            if (probe_was_active) {
                probe_drain_active_ticks += AkDiskProbeTicks() - probe_drain_start;
            }
        }
        if (status != AK_STATUS_SUCCESS) {
            AkDiskRecordCommandFailure(disk, status);
            AkDiskSetBroken(disk, status);
            shutting_down = TRUE;
        }

        if ((probe_flush_start != 0ull) && !ack_context.Active) {
            UINT64 probe_rt;

            probe_rt = AkDiskProbeTicks() - probe_flush_start;
            probe_rt_ticks += probe_rt;
            if (probe_rt > probe_max_rt_ticks) {
                probe_max_rt_ticks = probe_rt;
            }
            probe_flush_start = 0ull;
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

            {
                UINT64 probe_wait_start;

                probe_wait_start = AkDiskProbeTicks();
                wait_status = WaitForSingleObject(wait_handle, AK_DISK_SLOT_ENGINE_POLL_MS);
                probe_wait_ticks += AkDiskProbeTicks() - probe_wait_start;
            }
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

        {
            UINT64 probe_wait_start;

            probe_wait_start = AkDiskProbeTicks();
            wait_status = WaitForSingleObject(
                ack_context.AsyncIo.Overlapped.hEvent,
                AK_DISK_SLOT_ENGINE_POLL_MS);
            probe_wait_ticks += AkDiskProbeTicks() - probe_wait_start;
        }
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

    {
        double probe_scale;

        probe_scale = 1000000.0 / (double)AkDiskProbeTicksPerSecond();
        fprintf(stderr,
            "AKPROBE wack batches=%u full=%u ranges=%u avg_batch=%.2f "
            "rt_avg_us=%.1f rt_max_us=%.1f begin_avg_us=%.1f "
            "drain_avg_us=%.1f drain_active_avg_us=%.1f steal_avg_us=%.1f "
            "wait_us=%.0f wall_us=%.0f\n",
            probe_batches,
            probe_full_batches,
            probe_ranges,
            (probe_batches != 0u)
                ? ((double)probe_ranges / (double)probe_batches)
                : 0.0,
            (probe_batches != 0u)
                ? ((double)probe_rt_ticks * probe_scale) / (double)probe_batches
                : 0.0,
            (double)probe_max_rt_ticks * probe_scale,
            (probe_batches != 0u)
                ? ((double)probe_begin_ticks * probe_scale) / (double)probe_batches
                : 0.0,
            (probe_loop_start != 0ull)
                ? ((double)probe_drain_ticks * probe_scale)
                : 0.0,
            (probe_batches != 0u)
                ? ((double)probe_drain_active_ticks * probe_scale) / (double)probe_batches
                : 0.0,
            (probe_batches != 0u)
                ? ((double)probe_steal_ticks * probe_scale) / (double)probe_batches
                : 0.0,
            (double)probe_wait_ticks * probe_scale,
            probe_loop_start != 0ull
                ? (double)(AkDiskProbeTicks() - probe_loop_start) * probe_scale
                : 0.0);
        fflush(stderr);
    }

    AkDiskClearPendingWriteAcks(disk);
    AkDiskDestroyWriteAckFlushContext(&ack_context);
    return 0u;
}
