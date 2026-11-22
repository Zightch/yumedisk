#include "disk/state/state.h"

#define AK_DISK_RECOVERABLE_RETRY_DELAY_MS 10u

DWORD AkDiskGetRetryTick(void)
{
    return GetTickCount() + AK_DISK_RECOVERABLE_RETRY_DELAY_MS;
}

BOOLEAN AkDiskIsRetryReady(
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

BOOLEAN AkDiskIsStopRequested(
    const AK_DISK* disk)
{
    DWORD wait_status;

    if ((disk == NULL) || (disk->StopEvent == NULL)) {
        return TRUE;
    }

    wait_status = WaitForSingleObject(disk->StopEvent, 0u);
    return (BOOLEAN)(wait_status == WAIT_OBJECT_0);
}

BOOLEAN AkDiskIsRecoverableSlotStatus(
    AK_STATUS status)
{
    return (BOOLEAN)((status == AK_STATUS_DEVICE_NOT_READY) ||
                     (status == AK_STATUS_CANCELLED));
}

BOOLEAN AkDiskIsRecoverableWriteAckStatus(
    AK_STATUS status)
{
    /* 一批 ack 被主机暂时拒收（资源不足 / 找不到对应事件）时整批原样保留，
       下一轮重发。把这种一次性失败当成致命错误会把整块盘置 broken，正在飞的
       写 SRB 就永远等不到完成。 */
    return (BOOLEAN)(AkDiskIsRecoverableSlotStatus(status) ||
                     (status == AK_STATUS_NOT_FOUND) ||
                     (status == AK_STATUS_INSUFFICIENT_RESOURCES));
}

BOOLEAN AkDiskIsRecoverableEventSlotStatus(
    AK_STATUS status)
{
    return (BOOLEAN)(AkDiskIsRecoverableSlotStatus(status) ||
                     (status == AK_STATUS_NOT_FOUND));
}

/* 单调计时辅助（QPC），用于等待与退避的截止时间计算。 */
UINT64 AkDiskTimerTicks(VOID)
{
    LARGE_INTEGER value;

    QueryPerformanceCounter(&value);
    return (UINT64)value.QuadPart;
}

/* 把 QPC 计数换算成每秒的计数，用于换算等待时间。 */
UINT64 AkDiskTimerTicksPerSecond(VOID)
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

UINT64 AkDiskTimerDeltaNs(
    UINT64 start_ticks)
{
    const UINT64 end_ticks = AkDiskTimerTicks();
    const UINT64 frequency = AkDiskTimerTicksPerSecond();

    if (end_ticks <= start_ticks) {
        return 0ull;
    }

    return ((end_ticks - start_ticks) * 1000000000ull) / frequency;
}

void AkDiskRecordReadCopy(
    AK_DISK* disk,
    UINT64 elapsed_ns)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadCopyNs += elapsed_ns;
    disk->Stats.ReadCopyCount += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordReadCompletion(
    AK_DISK* disk,
    UINT64 elapsed_ns)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadCompletionNs += elapsed_ns;
    disk->Stats.ReadCompletionCount += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordReadSubmit(
    AK_DISK* disk,
    UINT64 elapsed_ns)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadSubmitNs += elapsed_ns;
    disk->Stats.ReadSubmitCount += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteSubmit(
    AK_DISK* disk,
    UINT64 elapsed_ns)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteSubmitNs += elapsed_ns;
    disk->Stats.WriteSubmitCount += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteCompletion(
    AK_DISK* disk,
    UINT64 elapsed_ns)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteCompletionNs += elapsed_ns;
    disk->Stats.WriteCompletionCount += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordReadQueueDepth(
    AK_DISK* disk,
    UINT32 pending_count,
    LONG slot_count)
{
    AcquireSRWLockExclusive(&disk->Lock);
    if (pending_count > disk->Stats.ReadPendingMax) {
        disk->Stats.ReadPendingMax = pending_count;
    }
    if (slot_count > 0 && (UINT32)slot_count > disk->Stats.ReadBatchSlotMax) {
        disk->Stats.ReadBatchSlotMax = (UINT32)slot_count;
    }
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordReadSlotPost(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadSlotPosts += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordReadSlotCompletion(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.ReadSlotCompletions += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteSlotPost(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteSlotPosts += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteSlotCompletion(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteSlotCompletions += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteAckFlush(
    AK_DISK* disk,
    UINT32 range_count)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteAckFlushes += 1ull;
    disk->Stats.WriteAckRanges += (UINT64)range_count;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordWriteAckRangeFailures(
    AK_DISK* disk,
    UINT32 failure_count)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.WriteAckRangeFailures += (UINT64)failure_count;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordFinalWriteCommitted(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.FinalWriteCommitted += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordFinalWriteRejected(
    AK_DISK* disk)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->Stats.FinalWriteRejected += 1ull;
    ReleaseSRWLockExclusive(&disk->Lock);
}

void AkDiskRecordCommandFailure(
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

void AkDiskRecordProtocolFailure(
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

void AkDiskSetBroken(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateBroken;
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}
UINT32 AkDiskCeilDivU32(
    UINT32 value,
    UINT32 divisor)
{
    return (UINT32)(((UINT64)value + (UINT64)divisor - 1ull) / (UINT64)divisor);
}

AK_STATUS AkDiskValidateParams(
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
       WAIT_FAILED，worker 会把盘置为 broken。读 worker 每批只等一个事件，不再受这条
       约束；写 worker 仍需一次等所有写槽事件。这里在建盘前就把越界的 queue_depth 与
       worker 数组合拒掉，避免运行期才以 WAIT_FAILED 的形式暴露。 */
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

    /* Direct write targets are optional, but a host that hands one out must
       also take the count back. */
    if ((disk_ops->write_target == NULL) !=
        (disk_ops->release_write_targets == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    return AK_STATUS_SUCCESS;
}

void AkDiskInitializeState(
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

void AkDiskSetLastError(
    AK_DISK* disk,
    AK_STATUS status)
{
    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.LastError = status;
    ReleaseSRWLockExclusive(&disk->Lock);
}

AK_STATUS AkDiskPrepareNotifyDataChanged(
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
