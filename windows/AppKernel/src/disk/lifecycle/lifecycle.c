#include "disk/disk.h"

#include "disk/handle/handle.h"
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

/* 释放盘对象内部资源：停 worker、清事件链表、关 StopEvent、清等待探针。
   不释放对象内存：对象与 entry 由最后一个 pin 收回。 */
static void AkDiskReleaseResources(
    AK_DISK* disk)
{
    AK_WRITE_EVENT_RECORD* active_events;
    AK_WRITE_EVENT_RECORD* finalized_events;

    if (disk == NULL) {
        return;
    }

    /* 先停 worker 再清链表：worker 停机过程中还会访问 disk->Session（记录失败、
       取 transport），会话必须保持有效。停机没有失败返回：worker 停不下来时
       AkDiskStopWorkers 不返回，不会把对象释放给仍在运行的线程。 */
    AkDiskStopWorkers(disk);

    /* 盘级事件现在由会话事件线程投递，它不属于本盘 worker，teardown 无法
       join 它。关宿主回调闸门并等已经进入的回调返回：teardown 返回后事件
       线程即使还持有该 target 的记录，也会在闸门处被挡下，不会再用这个盘的
       disk_ctx 调 on_event。 */
    AkDiskBlockHostCallbacks(disk);
    while (!AkDiskHostCallbacksIdle(disk)) {
        Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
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
}

/* 拆盘共用路径。调用方只负责"驱动侧已经确认这块盘不存在或不可达"这个前提；
   本地状态的置位、worker 停机、资源释放都在这里，AkDiskRemove 与
   AkSessionRemoveAllDisks / AkSessionClose 走同一条路径。函数没有失败返回：
   worker 停不下来时它不返回，调用方不需要（也不能）保留盘对象。
   会话链表与句柄表的摘除由随后的 AkDiskRetireEntry 负责。 */
void AkDiskTeardownEntry(
    AK_DISK_ENTRY* entry,
    AK_STATUS remove_status,
    AK_DISK_WAIT_STAGE stage)
{
    AK_DISK* disk;

    if ((entry == NULL) || (entry->Object == NULL)) {
        return;
    }

    disk = entry->Object;

    /* 只在置 Closed 到进入 worker 停机之间可见；StopWorkers 会把阶段细化成
       Join/Drain/Rejoin，结束后恢复本阶段。 */
    AkDiskWaitEnter(disk, stage);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateClosed;
    if (remove_status != AK_STATUS_SUCCESS) {
        disk->State.LastError = remove_status;
    }
    ReleaseSRWLockExclusive(&disk->Lock);

    AkDiskReleaseResources(disk);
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

/* 建盘失败收口：释放对象资源，若有 entry 则 retire（从表/链表摘除、归还
   句柄表引用并释放盘 entry 持有的 session 引用），否则直接释放尚未发布的
   对象内存；最后释放共享 LifecycleLock 与 create 自己的 session pin。
   任何失败路径都不能留下“表里还有 entry、对象已释放”的状态。 */
static AK_STATUS AkDiskAbortCreate(
    AK_SESSION_ENTRY* session_entry,
    AK_SESSION* session,
    AK_DISK_ENTRY* entry,
    AK_DISK* disk,
    AK_STATUS status)
{
    AkDiskSetLastError(disk, status);
    AkDiskReleaseResources(disk);

    if (entry != NULL) {
        AkDiskRetireEntry(entry);
    } else {
        AkFree(disk);
    }

    ReleaseSRWLockShared(&session->LifecycleLock);
    AkSessionReleaseEntry(session_entry);
    return status;
}

AK_STATUS AkDiskCreate(
    AK_SESSION* session_handle,
    const AK_DISK_PARAMS* params,
    const AK_DISK_OPS* disk_ops,
    void* disk_ctx,
    AK_DISK** out_disk)
{
    AK_SESSION_ENTRY* session_entry;
    AK_SESSION* session;
    AK_DISK* disk;
    AK_DISK_ENTRY* entry;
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

    /* 建盘也走会话句柄：pin 在 create 全程保活 session，盘 entry 再持有一份
       引用直到盘被释放。close 与 create 因此可以安全并发——close 会等这次
       create 的 pin 归还，迟到 create 在会话已 retire 时得到 NOT_FOUND。 */
    status = AkSessionLookupPin(session_handle, &session_entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    session = session_entry->Object;
    entry = NULL;

    disk = (AK_DISK*)AkAllocZero(sizeof(*disk));
    if (disk == NULL) {
        AkSessionReleaseEntry(session_entry);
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
        AkFree(disk);
        AkSessionReleaseEntry(session_entry);
        return status;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.Lifecycle = AkStateStarting;
    ReleaseSRWLockExclusive(&disk->Lock);

    /* 共享门从发布到 *out_disk 全程持有：sweep/close 必须等建盘完整收口，
       不会看到半初始化的盘，也不会在建盘返回前释放它。 */
    AcquireSRWLockShared(&session->LifecycleLock);

    status = AkSessionAcquireTransport(session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        return AkDiskAbortCreate(session_entry, session, NULL, disk, status);
    }

    status = AkDiskHandleCreate(session_entry, disk, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return AkDiskAbortCreate(session_entry, session, NULL, disk, status);
    }

    status = AkSessionRegisterDiskEntry(session, entry, &runtime_id);
    if (status != AK_STATUS_SUCCESS) {
        return AkDiskAbortCreate(session_entry, session, entry, disk, status);
    }

    (void)runtime_id;

    /* DELETE_PENDING（该 target 还有未消费的 TargetRemoved）原样返回给宿主：
       不重试、不额外等待。本地 entry 由随后的 abort 收回。 */
    status = AkProtocolCreateDisk(control_file, session_id, &disk->Params);
    if (status != AK_STATUS_SUCCESS) {
        return AkDiskAbortCreate(session_entry, session, entry, disk, status);
    }

    /* 建盘在前、起 worker 在后：读 worker 一启动就会投读槽，投得太早时盘还不存在，
       驱动会按 STATUS_DEVICE_NOT_CONNECTED 拒掉。盘已经建好但槽还没投进来的这段时间，
       系统发来的读写会在驱动里正常 pending，槽一到就被填。 */
    status = AkDiskStartWorkers(disk);
    if (status != AK_STATUS_SUCCESS) {
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        return AkDiskAbortCreate(session_entry, session, entry, disk, status);
    }

    status = AkDiskPrimeReadAvailability(disk);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskSignalWorkerStop(disk);
        (void)AkProtocolRemoveDisk(control_file, session_id, disk->Params.TargetId, 0u);
        return AkDiskAbortCreate(session_entry, session, entry, disk, status);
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
        return AkDiskAbortCreate(session_entry, session, entry, disk, status);
    }

    *out_disk = AkDiskHandleFromEntry(entry);
    ReleaseSRWLockShared(&session->LifecycleLock);
    AkSessionReleaseEntry(session_entry);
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

AK_STATUS AkDiskRemove(AK_DISK* handle)
{
    AK_DISK_ENTRY* entry;
    AK_DISK* disk;
    AK_SESSION* session;
    HANDLE control_file;
    UINT64 session_id;
    AK_STATUS status;
    AK_STATUS remove_status;

    if (handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 先 lookup+pin：句柄是纯 id，lookup 不解引用旧对象，所以重复/并发
       remove 不会碰到已释放内存。pin 之后 entry/object/session 都由引用
       计数和会话生命周期门保活。 */
    status = AkDiskLookupPin(handle, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    disk = entry->Object;
    session = entry->Session;

    /* 与 sweep / close 互斥；共享门内会话不会被释放。 */
    AcquireSRWLockShared(&session->LifecycleLock);

    /* 等门期间另一个拆除者可能已经 retire 了本 entry（例如 sweep 完成）。 */
    if (AkDiskEntryIsRetired(entry)) {
        ReleaseSRWLockShared(&session->LifecycleLock);
        AkDiskUnpin(entry);
        return AK_STATUS_NOT_FOUND;
    }

    AcquireSRWLockExclusive(&disk->Lock);
    if ((disk->State.Lifecycle == AkStateRemoving) ||
        (disk->State.Lifecycle == AkStateClosed)) {
        /* 拆除权已经在另一个调用者手里，本次不碰对象；状态由它推进。 */
        ReleaseSRWLockExclusive(&disk->Lock);
        ReleaseSRWLockShared(&session->LifecycleLock);
        AkDiskUnpin(entry);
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
    status = AkSessionAcquireTransport(session, &control_file, &session_id);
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
                !AkSessionIsTransportAvailable(session)) {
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

    AkDiskTeardownEntry(entry, remove_status, AkDiskWaitStageTeardown);

    /* 先 retire 再发 DiskRemoved：这样宿主收到事件时旧盘句柄已经失效，
       用同一句柄查询会得到 NOT_FOUND，而不是在 teardown 的长窗口里看到
       Removing/Closed。remove 自己仍持有 pin，对象和会话在发送事件时都有效。 */
    AkDiskRetireEntry(entry);
    (void)AkDiskEmitLifecycleEvent(disk, AkResponseDiskRemoved, remove_status);

    ReleaseSRWLockShared(&session->LifecycleLock);

    /* 先放会话门再 unpin：close 在独占门内只 retire、不等待 pin，避免
       “remove 持 pin 等门、close 持门等 pin”的死锁。 */
    AkDiskUnpin(entry);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskNotifyDataChanged(AK_DISK* handle)
{
    AK_DISK_ENTRY* entry;
    AK_DISK* disk;
    AK_SESSION* target_session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS status;

    if (handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskLookupPin(handle, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    disk = entry->Object;

    /* 这里故意不取会话 LifecycleLock：notify 可能由 worker 的宿主回调在
       同步栈上调用，而 close/RemoveAll 持独占门等待 worker join，取共享门
       会形成“close 等 worker、worker 等门”的死锁。盘 pin 保证 entry 与
       disk->Session 在调用期间有效；会话对象由盘 entry 持有的引用保活；
       close 会等这次 pin 归还后才销毁 transport/队列。 */
    if (AkDiskEntryIsRetired(entry)) {
        AkDiskUnpin(entry);
        return AK_STATUS_NOT_FOUND;
    }

    status = AkDiskPrepareNotifyDataChanged(disk, &target_session, &target_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskUnpin(entry);
        return status;
    }

    status = AkSessionAcquireTransport(target_session, &control_file, &session_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
        AkDiskUnpin(entry);
        return status;
    }

    status = AkProtocolNotifyDataChanged(control_file, session_id, target_id);
    if (status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, status);
    }

    AkDiskUnpin(entry);
    return status;
}

AK_STATUS AkDiskReportStagingAdopted(
    AK_DISK* handle,
    LONG status,
    UINT32 adopted_count,
    UINT32 remaining_count,
    UINT32 attempt)
{
    AK_DISK_ENTRY* entry;
    AK_DISK* disk;
    AK_SESSION* target_session;
    HANDLE control_file;
    UINT64 session_id;
    UINT32 target_id;
    AK_STATUS command_status;

    if (handle == NULL) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    command_status = AkDiskLookupPin(handle, &entry);
    if (command_status != AK_STATUS_SUCCESS) {
        return command_status;
    }

    disk = entry->Object;

    /* 与 AkDiskNotifyDataChanged 相同：不取 LifecycleLock，避免宿主在 worker
       回调栈上同步 report 时与 close 的独占门 + worker join 互等。盘 pin 与
       盘 entry 的会话引用保证 disk->Session 和 transport 在调用期间有效。 */
    if (AkDiskEntryIsRetired(entry)) {
        AkDiskUnpin(entry);
        return AK_STATUS_NOT_FOUND;
    }

    command_status = AkDiskPrepareNotifyDataChanged(disk, &target_session, &target_id);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskUnpin(entry);
        return command_status;
    }

    command_status = AkSessionAcquireTransport(target_session, &control_file, &session_id);
    if (command_status != AK_STATUS_SUCCESS) {
        AkDiskRecordCommandFailure(disk, command_status);
        AkDiskUnpin(entry);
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
    }

    AkDiskUnpin(entry);
    return command_status;
}

AK_STATUS AkDiskQueryState(
    AK_DISK* handle,
    AK_DISK_STATE* out_state)
{
    AK_DISK_ENTRY* entry;
    AK_STATUS status;

    if ((handle == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskLookupPin(handle, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockShared(&entry->Object->Lock);
    *out_state = entry->Object->State;
    ReleaseSRWLockShared(&entry->Object->Lock);

    AkDiskUnpin(entry);
    return AK_STATUS_SUCCESS;
}

AK_STATUS AkDiskQueryStats(
    AK_DISK* handle,
    AK_DISK_STATS* out_stats)
{
    AK_DISK_ENTRY* entry;
    AK_STATUS status;

    if ((handle == NULL) || (out_stats == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskLookupPin(handle, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    AcquireSRWLockShared(&entry->Object->Lock);
    *out_stats = entry->Object->Stats;
    ReleaseSRWLockShared(&entry->Object->Lock);

    AkDiskUnpin(entry);
    return AK_STATUS_SUCCESS;
}

/* 只读等待探针。共享锁用 TryAcquire：teardown 即使正持排他锁（只可能是在
   很短的区间里），查询也立即返回 DEVICE_NOT_READY，不会排在挂死的拆除流程
   后面。pin 覆盖整个快照，retire 之后 lookup 直接返回 NOT_FOUND；teardown
   期间（entry 尚未 retire）查询照常返回阶段，便于观察卡住的 join。
   查询不取 LifecycleLock：诊断不排在任何拆除门后面。 */
AK_STATUS AkDiskQueryWaitState(
    AK_DISK* handle,
    AK_DISK_WAIT_STATE* out_state)
{
    AK_DISK_ENTRY* entry;
    AK_DISK* disk;
    AK_STATUS status;
    UINT64 now;

    if ((handle == NULL) || (out_state == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    status = AkDiskLookupPin(handle, &entry);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    disk = entry->Object;

    (void)memset(out_state, 0, sizeof(*out_state));

    if (!TryAcquireSRWLockShared(&disk->Lock)) {
        AkDiskUnpin(entry);
        return AK_STATUS_DEVICE_NOT_READY;
    }
    ReleaseSRWLockShared(&disk->Lock);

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

    AkDiskUnpin(entry);
    return AK_STATUS_SUCCESS;
}
