#include "disk/disk.h"

#include "disk/internal.h"
#include "disk/read/batch/batch.h"
#include "disk/state/state.h"
#include "disk/worker/worker.h"
#include "disk/write/slot/slot.h"
#include "disk/write/track/track.h"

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

    /* 先停 worker 再摘链表：worker 停机过程中还会访问 disk->Session（记录失败、
       取 transport），会话与链表必须保持有效。停机没有失败返回：worker 停不
       下来时 AkDiskStopWorkers 不返回，不会把对象释放给仍在运行的线程。 */
    AkDiskStopWorkers(disk);

    if (disk->RegisteredInSession && (disk->Session != NULL)) {
        AkSessionUnregisterDisk(disk->Session, disk);
    }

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
    AkDiskWaitLeave(disk);
    AkFree(disk);
}

void AkDiskDestroyDetached(
    AK_DISK* disk)
{
    AkDiskDestroy(disk);
}

/* 拆盘共用路径。调用方只负责"驱动侧已经确认这块盘不存在或不可达"这个前提；
   本地状态的置位、worker 停机、注销和销毁都在这里，AkDiskRemove 与
   AkSessionRemoveAllDisks 走同一条路径。函数没有失败返回：worker 停不下来
   时它不返回，调用方不需要（也不能）保留盘对象。 */
void AkDiskTeardownWithStage(
    AK_DISK* disk,
    AK_STATUS remove_status,
    AK_DISK_WAIT_STAGE stage)
{
    if (disk == NULL) {
        return;
    }

    /* 只在置 Closed 到进入 worker 停机之间可见；StopWorkers 会把阶段细化成
       Join/Drain/Rejoin，结束后恢复本阶段，销毁收尾时再清回 Idle。 */
    AkDiskWaitEnter(disk, stage);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    if (remove_status != AK_STATUS_SUCCESS) {
        disk->State.LastError = remove_status;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    AkDiskDestroy(disk);
}

void AkDiskTeardown(
    AK_DISK* disk,
    AK_STATUS remove_status)
{
    AkDiskTeardownWithStage(disk, remove_status, AkDiskWaitStageTeardown);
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
    /* 起步批大小按常见 offered depth 取小值；worker 分配缓冲的上限仍是
       AkDiskInitialReadBatchSlots（QueueDepth 允许的满批），AIMD 只能在这个
       上限内回升（见 AkDiskGrowReadBatchSlots）。 */
    disk->ReadBatchSlotCount = AkDiskInitialReadBatchActiveSlots(params);
    disk->WriteBatchSlotCount = AkDiskInitialWriteBatchActiveSlots(params);
    disk->DiskOps = *disk_ops;
    disk->DiskCtx = disk_ctx;
    InitializeSRWLock(&disk->Lock);
    InitializeSRWLock(&disk->WriteTrackLock);
    AkDiskInitializeState(disk);

    disk->StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (disk->StopEvent == NULL) {
        status = AkFromWin32Error(GetLastError());
        (void)AkDiskDestroy(disk);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateStarting;
    ReleaseSRWLockExclusive(&disk->Lock);

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        (void)AkDiskDestroy(disk);
        return status;
    }

    status = AkSessionRegisterDisk(session, disk, &runtime_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        (void)AkDiskDestroy(disk);
        return status;
    }

    (void)runtime_id;

    status = AkDiskStartWorkers(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        (void)AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskPrimeReadAvailability(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        (void)AkDiskDestroy(disk);
        return status;
    }

    status = AkProtocolCreateDisk(control_file, session_id, &disk->Params);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskStopWorkers(disk);
        (void)AkDiskDestroy(disk);
        return status;
    }

    status = AkDiskStartEventWorker(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, status);
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        AkDiskStopWorkers(disk);
        (void)AkDiskDestroy(disk);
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
        (void)AkDiskDestroy(disk);
        return status;
    }

    *out_disk = disk;
    return AK_STATUS_SUCCESS;
}

/* 删除重试间隔。BUSY 通常是另一个生命周期入口正好在跑，DELETE_PENDING 是
   会话关闭清扫正在进行；两者都只需要短暂退避。重试不设上限，直到拿到确定
   结果，或者会话已经不可用、再试也不会成功。 */
#define AK_DISK_REMOVE_RETRY_DELAY_MS 10u

static BOOLEAN AkDiskRemoveStatusIsRetryable(
    AK_STATUS status)
{
    return (BOOLEAN)(
        (status == AK_STATUS_DEVICE_BUSY) ||
        (status == AK_STATUS_DELETE_PENDING) ||
        (status == AK_STATUS_TIMEOUT) ||
        (status == AK_STATUS_CANCELLED) ||
        (status == AK_STATUS_UNSUCCESSFUL));
}

/* 宿主参数错误：同一个 target 或会话号被拆盘命令用错，重试不会变好。
   debug 记下快照并触发调试断点；release 继续按“target 不可达”收口，让
   会话关闭清扫兜住可能残留的驱动侧 target。 */
static void AkDiskRemoveFatal(
    AK_DISK* disk,
    AK_STATUS status)
{
    AkDiskSetLastError(disk, status);

#ifndef NDEBUG
    DebugBreak();
#endif
}

AK_STATUS AkDiskRemove(AK_DISK* disk)
{
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_STATUS remove_status;
    AK_SESSION* session;

    if (disk == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 拆盘会释放 disk，拆卸锁必须通过提前保存的 session 指针释放。 */
    session = disk->Session;
    if (session == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 与会话 sweep / AkSessionDestroy 共用拆卸锁：sweep 不能释放一个还在
       重试 REMOVE_DISK 的盘，单盘拆除也不会与 REMOVE_ALL 交错。 */
    AcquireSRWLockExclusive(&session->TeardownLock);

    AcquireSRWLockExclusive(&disk->Lock);
    if ((disk->State.Lifecycle == AkStateRemoving) ||
        (disk->State.Lifecycle == AkStateClosed)) {
        /* 拆除权已经在另一个调用者手里，本次不碰对象；状态由它推进。 */
        ReleaseSRWLockExclusive(&disk->Lock);
        ReleaseSRWLockExclusive(&session->TeardownLock);
        return AK_STATUS_DEVICE_BUSY;
    }
    disk->State.Lifecycle = AkStateRemoving;
    disk->State.LastError = AK_STATUS_SUCCESS;
    ReleaseSRWLockExclusive(&disk->Lock);

    /* 先只发停止信号，不在这里 join：REMOVE_DISK 要先把 worker 已经提交的批
       走完，target 才会被拆除；先 join worker 会和 SCSI 的 target 拆除互等。 */
    AkDiskSignalWorkerStop(disk);

    control_file = NULL;
    session_id = 0ull;
    status = AkSessionAcquireTransport(disk->Session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        /* 会话已经不可用：target 对宿主不再可达，这是确定结果。事件里保留
           诊断状态，盘对象仍然释放。 */
        remove_status = status;
    } else {
        remove_status = AK_STATUS_SUCCESS;
        AkDiskWaitEnter(disk, AkDiskWaitStageRemoveDiskRetry);
        for (;;) {
            status = AkProtocolRemoveDisk(
                control_file,
                session_id,
                disk->Params.TargetId,
                0u);
            if ((status == AK_STATUS_SUCCESS) || (status == AK_STATUS_NOT_FOUND)) {
                /* target 已不存在，或本来就不存在。 */
                remove_status = AK_STATUS_SUCCESS;
                break;
            }

            if ((status == AK_STATUS_INVALID_PARAMETER) ||
                (status == AK_STATUS_SHARING_VIOLATION)) {
                AkDiskRemoveFatal(disk, status);
                remove_status = status;
                break;
            }

            if (!AkDiskRemoveStatusIsRetryable(status) ||
                !AkSessionIsTransportAvailable(disk->Session)) {
                remove_status = status;
                break;
            }

            Sleep(AK_DISK_REMOVE_RETRY_DELAY_MS);
        }
        AkDiskWaitLeave(disk);
    }

    if (remove_status != AK_STATUS_SUCCESS) {
        AkDiskSetLastError(disk, remove_status);
    }

    /* Status 只作诊断：宿主收到事件时盘对象已经被释放，不能据此保留 handle。 */
    (void)AkDiskEmitLifecycleEvent(disk, AkResponseDiskRemoved, remove_status);

    AkDiskTeardown(disk, remove_status);
    ReleaseSRWLockExclusive(&session->TeardownLock);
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

AK_STATUS AkDiskReportStagingAdopted(
    AK_DISK* disk,
    LONG status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt)
{
    AK_SESSION* session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS command_status;

    command_status = AkDiskPrepareNotifyDataChanged(disk, &session, &target_id);
    if (command_status != AK_STATUS_SUCCESS) {
        return command_status;
    }

    command_status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, command_status);
        return command_status;
    }

    command_status = AkProtocolAdoptStagingAck(
        control_file,
        session_id,
        target_id,
        status,
        adopted_count,
        remaining_count,
        attempt);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, command_status);
        return command_status;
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

/* 只读等待探针。共享锁用 TryAcquire：teardown 即使正持排他锁（只可能是在
   很短的区间里），查询也立即返回 DEVICE_NOT_READY，不会排在挂死的拆除流程
   后面。等待阶段字段本身都是 Interlocked 读写，锁只用来确认对象生命周期。
   判定"仍可用"看 RegisteredInSession 而不是 Lifecycle：teardown 会先把
   Lifecycle 置 Closed 再停 worker，若按 Closed 返回 NOT_FOUND，就正好看不到
   卡在 join 的阶段；真正不可用是 AkDiskDestroy 注销之后。调用方约定只对仍
   注册的句柄查询，本函数不负责在注销后保活对象。 */
AK_STATUS AkDiskQueryWaitState(
    AK_DISK* disk,
    AK_DISK_WAIT_STATE* out_state)
{
    BOOLEAN registered;
    UINT64 now;

    if ((disk == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(out_state, 0, sizeof(*out_state));

    if (!TryAcquireSRWLockShared(&disk->Lock)) {
        return AK_STATUS_DEVICE_NOT_READY;
    }
    registered = disk->RegisteredInSession;
    ReleaseSRWLockShared(&disk->Lock);

    if (!registered) {
        return AK_STATUS_NOT_FOUND;
    }

    out_state->Stage = (AK_DISK_WAIT_STAGE)InterlockedCompareExchange(
        &disk->WaitStage,
        0,
        0);
    out_state->TargetId = (UINT32)InterlockedCompareExchange(
        &disk->WaitTargetId,
        0,
        0);
    out_state->Generation = (UINT32)InterlockedCompareExchange(
        &disk->WaitGeneration,
        0,
        0);
    out_state->StageStartTick = (UINT64)InterlockedCompareExchange64(
        &disk->WaitStartTick,
        0,
        0);
    out_state->HostCallbacksActive = (UINT32)InterlockedCompareExchange(
        &disk->HostCallbacksActive,
        0,
        0);
    out_state->WorkersTotal = (UINT32)InterlockedCompareExchange(
        &disk->WaitWorkersTotal,
        0,
        0);
    out_state->WorkersRemaining = (UINT32)InterlockedCompareExchange(
        &disk->WaitWorkersRemaining,
        0,
        0);

    now = GetTickCount64();
    if ((out_state->Stage != AkDiskWaitStageIdle) &&
        (out_state->StageStartTick != 0ull) &&
        (now >= out_state->StageStartTick)) {
        out_state->StageElapsedMs = now - out_state->StageStartTick;
    }

    return AK_STATUS_SUCCESS;
}
