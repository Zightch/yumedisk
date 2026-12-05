#include "disk/state/state.h"

#define AK_DISK_RECOVERABLE_RETRY_DELAY_MS 10u

/* 先登记再复查闸门：停机侧关闸后，任何"登记时闸门还开着"的线程都必须在
   真正调用宿主前看到闸门已关并退出。两个方向都用 Interlocked，避免编译器
   把复查提升到登记之前。 */
BOOLEAN AkDiskEnterHostCallback(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return FALSE;
    }

    (void)InterlockedIncrement(&disk->HostCallbacksActive);
    if (InterlockedCompareExchange(&disk->HostCallbacksBlocked, 0, 0) != 0) {
        (void)InterlockedDecrement(&disk->HostCallbacksActive);
        return FALSE;
    }

    return TRUE;
}

/* 必须执行入口：归还类回调（release_write_slot_buffer、release_write_targets）
   即使闸门已关也要进入宿主。它们只归还借出的缓冲/媒体租约，不再发起新工作；
   跳过会让宿主的计数永远回不到零。登记同样计入 HostCallbacksActive，所以停机
   侧的等待会等到归还完成。 */
BOOLEAN AkDiskEnterHostCallbackMustRun(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return FALSE;
    }

    (void)InterlockedIncrement(&disk->HostCallbacksActive);
    return TRUE;
}

void AkDiskLeaveHostCallback(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    (void)InterlockedDecrement(&disk->HostCallbacksActive);
}

void AkDiskBlockHostCallbacks(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    (void)InterlockedExchange(&disk->HostCallbacksBlocked, 1);
}

BOOLEAN AkDiskHostCallbacksIdle(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return TRUE;
    }

    return (BOOLEAN)(InterlockedCompareExchange(
        &disk->HostCallbacksActive,
        0,
        0) == 0);
}

/* 等待阶段探针只写诊断字段，不改变任何同步语义。先写目标/起始 tick，推进
   Generation，最后切 Stage：查询侧看到新 Stage 时，配套的起始信息已经就绪。 */
static void AkDiskWaitMark(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage)
{
    (void)InterlockedExchange(&disk->WaitTargetId, (LONG)disk->Params.TargetId);
    (void)InterlockedExchange64(
        &disk->WaitStartTick,
        (LONG64)GetTickCount64());
    (void)InterlockedIncrement(&disk->WaitGeneration);
    (void)InterlockedExchange(&disk->WaitStage, (LONG)stage);
}

void AkDiskWaitEnter(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage)
{
    LONG previous;
    LONG64 previous_tick;
    LONG depth;

    if (disk == NULL) {
        return;
    }

    /* 先保存外层阶段和起始 tick，再写新阶段；查询侧不会看到“新阶段 +
       旧起始 tick”的瞬间（Mark 内部最后才切 Stage）。固定深度栈覆盖
       RemoveRetry -> Teardown -> StopWorkers join 这类嵌套。 */
    previous = InterlockedCompareExchange(&disk->WaitStage, 0, 0);
    previous_tick = InterlockedCompareExchange64(&disk->WaitStartTick, 0, 0);
    depth = InterlockedCompareExchange(&disk->WaitDepth, 0, 0);
    if (depth >= 0 && depth < (LONG)AK_DISK_WAIT_STACK_DEPTH) {
        (void)InterlockedExchange(&disk->WaitStageStack[depth], previous);
        (void)InterlockedExchange64(&disk->WaitTickStack[depth], previous_tick);
        (void)InterlockedIncrement(&disk->WaitDepth);
    }
    AkDiskWaitMark(disk, stage);
}

void AkDiskWaitTransition(
    AK_DISK* disk,
    AK_DISK_WAIT_STAGE stage)
{
    if (disk == NULL) {
        return;
    }

    /* 同一层内换阶段，不碰外层保存值。 */
    AkDiskWaitMark(disk, stage);
}

void AkDiskWaitLeave(
    AK_DISK* disk)
{
    LONG depth;
    LONG restored_stage;
    LONG64 restored_tick;

    if (disk == NULL) {
        return;
    }

    depth = InterlockedCompareExchange(&disk->WaitDepth, 0, 0);
    if (depth > 0 && depth <= (LONG)AK_DISK_WAIT_STACK_DEPTH) {
        (void)InterlockedDecrement(&disk->WaitDepth);
        depth--;
        restored_stage = InterlockedCompareExchange(
            &disk->WaitStageStack[depth],
            (LONG)AkDiskWaitStageIdle,
            (LONG)AkDiskWaitStageIdle);
        restored_tick = InterlockedCompareExchange64(
            &disk->WaitTickStack[depth],
            0,
            0);
        (void)InterlockedIncrement(&disk->WaitGeneration);
        if (restored_stage != (LONG)AkDiskWaitStageIdle) {
            (void)InterlockedExchange64(&disk->WaitStartTick, restored_tick);
        }
        (void)InterlockedExchange(&disk->WaitStage, restored_stage);
        return;
    }

    (void)InterlockedIncrement(&disk->WaitGeneration);
    (void)InterlockedExchange(&disk->WaitStage, (LONG)AkDiskWaitStageIdle);
}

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

    /* The write slot buffer pair is mandatory: stage_write takes ownership of
       the slot and the slot always hands its last buffer back. A missing half
       would either leak every slot or crash on teardown, so reject it here. */
    if ((disk_ops->acquire_write_slot_buffer == NULL) ||
        (disk_ops->release_write_slot_buffer == NULL)) {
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
