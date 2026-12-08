#include "disk/worker/worker.h"

#include "disk/event/event.h"
#include "disk/read/worker/worker.h"
#include "disk/state/state.h"
#include "disk/write/worker/worker.h"

static void AkDiskFreeWorkerArrays(
    AK_DISK* disk);

#ifndef NDEBUG
static BOOLEAN AkDiskJoinAllWorkers(
    AK_DISK* disk,
    UINT64 deadline);

#endif

#ifdef NDEBUG
static void AkDiskJoinAllWorkersInfinite(
    AK_DISK* disk);
#endif

#ifndef NDEBUG
static void AkDiskStopWorkersFatal(
    AK_DISK* disk);
#endif

/* 停机探针的 worker 计数：以实际创建成功的线程句柄为准。slot 数为 0 的
   worker 不建线程，不能算进 total。计数只在停机入口重置、每次 join 成功
   后减一，属于阶段转换而非每轮轮询。 */
static UINT32 AkDiskCountLiveWorkers(
    const AK_DISK* disk)
{
    UINT32 count;
    UINT32 index;

    count = 0u;
    if (disk->ReadWorkerThreads != NULL) {
        for (index = 0u; index < disk->Params.ReadWorkerCount; ++index) {
            if (disk->ReadWorkerThreads[index] != NULL) {
                count += 1u;
            }
        }
    }
    if (disk->WriteWorkerThreads != NULL) {
        for (index = 0u; index < disk->Params.WriteWorkerCount; ++index) {
            if (disk->WriteWorkerThreads[index] != NULL) {
                count += 1u;
            }
        }
    }
    if (disk->EventWorkerThread != NULL) {
        count += 1u;
    }

    return count;
}

static void AkDiskResetWaitWorkerCounts(
    AK_DISK* disk)
{
    LONG total;

    total = (LONG)AkDiskCountLiveWorkers(disk);
    (void)InterlockedExchange(&disk->WaitWorkersTotal, total);
    (void)InterlockedExchange(&disk->WaitWorkersRemaining, total);
}

static void AkDiskNoteWorkerJoined(
    AK_DISK* disk)
{
    if (InterlockedCompareExchange(&disk->WaitWorkersRemaining, 0, 0) > 0) {
        (void)InterlockedDecrement(&disk->WaitWorkersRemaining);
    }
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

AK_STATUS AkDiskStartEventWorker(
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

/* 单调时钟的截止点：从当前时刻起再给 budget_ms 毫秒。QPC 换算成毫秒时向上
   取整，避免 <1 ms 的剩余被当成已超时。 */
/* 预算与有界 join 只在 debug 构建使用；release 的停机没有期限。 */
#ifndef NDEBUG
static UINT64 AkDiskDeadlineAfterMs(
    UINT64 budget_ms)
{
    UINT64 per_second;
    UINT64 budget_ticks;

    per_second = AkDiskTimerTicksPerSecond();
    budget_ticks = ((budget_ms * per_second) + 999ull) / 1000ull;

    return AkDiskTimerTicks() + budget_ticks;
}

static UINT64 AkDiskStopDeadline(
    void)
{
    return AkDiskDeadlineAfterMs((UINT64)AK_DISK_STOP_JOIN_BUDGET_MS);
}

/* 返回 TRUE 表示还有剩余预算，*out_ms 是给 WaitForSingleObject 用的毫秒数。 */
static BOOLEAN AkDiskRemainingStopMs(
    UINT64 deadline,
    DWORD* out_ms)
{
    UINT64 now;
    UINT64 per_second;
    UINT64 remaining;
    UINT64 ms;

    now = AkDiskTimerTicks();
    if (now >= deadline) {
        *out_ms = 0u;
        return FALSE;
    }

    per_second = AkDiskTimerTicksPerSecond();
    remaining = deadline - now;
    ms = ((remaining * 1000ull) + per_second - 1ull) / per_second;
    if (ms == 0ull) {
        ms = 1ull;
    }
    if (ms > (UINT64)MAXDWORD) {
        ms = (UINT64)MAXDWORD;
    }

    *out_ms = (DWORD)ms;
    return TRUE;
}

/* 逐个 join；预算耗尽时立即失败。已经退出的线程句柄会被关闭并置空，所以
   失败后再次调用只会继续等待剩下的线程。 */
static BOOLEAN AkDiskJoinThreadBounded(
    AK_DISK* disk,
    HANDLE* thread,
    UINT64 deadline)
{
    DWORD remaining_ms;

    if ((thread == NULL) || (*thread == NULL)) {
        return TRUE;
    }

    if (!AkDiskRemainingStopMs(deadline, &remaining_ms)) {
        return FALSE;
    }

    if (WaitForSingleObject(*thread, remaining_ms) != WAIT_OBJECT_0) {
        return FALSE;
    }

    CloseHandle(*thread);
    *thread = NULL;
    AkDiskNoteWorkerJoined(disk);
    return TRUE;
}

static BOOLEAN AkDiskJoinWorkerArrayBounded(
    AK_DISK* disk,
    HANDLE* threads,
    UINT32 worker_count,
    UINT64 deadline)
{
    UINT32 index;
    BOOLEAN all_stopped;

    if (threads == NULL) {
        return TRUE;
    }

    all_stopped = TRUE;
    for (index = 0u; index < worker_count; ++index) {
        if (!AkDiskJoinThreadBounded(disk, &threads[index], deadline)) {
            all_stopped = FALSE;
        }
    }

    return all_stopped;
}
#endif

AK_STATUS AkDiskStartWorkers(
    AK_DISK* disk)
{
    AK_STATUS status;

    /* 页交付介质（MediaSection != 0）：微端口映射同一批页、按 SRB 直接锁页
       读写，读写请求根本不经过槽队列。这时再起读写 worker 只会不停投空批，
       每个批都立刻按 IDLE 返回，白白烧 IOCTL 和 CPU。事件 worker 照旧。 */
    if (disk->Params.MediaSection != 0) {
        return AK_STATUS_SUCCESS;
    }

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

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.ReadWorkersRunning = TRUE;
    disk->State.WriteWorkersRunning = TRUE;
    ReleaseSRWLockExclusive(&disk->Lock);

    return AK_STATUS_SUCCESS;
}

void AkDiskSignalWorkerStop(
    AK_DISK* disk)
{
    if (disk == NULL) {
        return;
    }

    if (disk->StopEvent != NULL) {
        SetEvent(disk->StopEvent);
    }
}

void AkDiskStopWorkers(
    AK_DISK* disk)
{
#ifndef NDEBUG
    UINT64 deadline;
#endif

    if (disk == NULL) {
        return;
    }

    AkDiskSignalWorkerStop(disk);
    AkDiskResetWaitWorkerCounts(disk);

#ifdef NDEBUG
    /* release：停机没有预算，join 一直等到全部 worker 退出。收不干净时
       停在下面，不把仍被 worker 引用的对象交回宿主。 */
    AkDiskWaitEnter(disk, AkDiskWaitStageStopWorkersJoin);
    AkDiskJoinAllWorkersInfinite(disk);
    AkDiskWaitLeave(disk);
#else
    /* debug：先给一个总预算；收不干净就关宿主回调闸门，等已经进入的回调
       返回，再给一次预算。仍收不干净说明停机路径本身有问题，记录后触发
       调试断点，由调用方之外的调试器接管。 */
    AkDiskWaitEnter(disk, AkDiskWaitStageStopWorkersJoin);
    deadline = AkDiskStopDeadline();
    if (!AkDiskJoinAllWorkers(disk, deadline)) {
        AkDiskWaitTransition(disk, AkDiskWaitStageHostCallbackDrain);
        AkDiskBlockHostCallbacks(disk);
        while (!AkDiskHostCallbacksIdle(disk)) {
            Sleep(AK_DISK_SLOT_ENGINE_POLL_MS);
        }

        AkDiskWaitTransition(disk, AkDiskWaitStageStopWorkersRejoin);
        deadline = AkDiskStopDeadline();
        if (!AkDiskJoinAllWorkers(disk, deadline)) {
            /* 停在不再返回的路径上，Rejoin 阶段保持可见。 */
            AkDiskStopWorkersFatal(disk);
        }
    }

    AkDiskWaitLeave(disk);
#endif

    AkDiskFreeWorkerArrays(disk);

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.ReadWorkersRunning = FALSE;
    disk->State.WriteWorkersRunning = FALSE;
    ReleaseSRWLockExclusive(&disk->Lock);
}

#ifndef NDEBUG
static BOOLEAN AkDiskJoinAllWorkers(
    AK_DISK* disk,
    UINT64 deadline)
{
    BOOLEAN all_stopped;

    all_stopped = TRUE;
    if (!AkDiskJoinWorkerArrayBounded(
            disk,
            disk->ReadWorkerThreads,
            disk->Params.ReadWorkerCount,
            deadline)) {
        all_stopped = FALSE;
    }
    if (!AkDiskJoinWorkerArrayBounded(
            disk,
            disk->WriteWorkerThreads,
            disk->Params.WriteWorkerCount,
            deadline)) {
        all_stopped = FALSE;
    }

    /* 即使前面的线程没停，也要给 event 线程发出完成机会；它同样依赖
       CancelIoEx 把 hEvent 唤醒。 */
    if (!AkDiskJoinThreadBounded(disk, &disk->EventWorkerThread, deadline)) {
        all_stopped = FALSE;
    }

    return all_stopped;
}
#endif

#ifdef NDEBUG
static void AkDiskJoinWorkerArrayInfinite(
    AK_DISK* disk,
    HANDLE* threads,
    UINT32 worker_count)
{
    UINT32 index;

    if (threads == NULL) {
        return;
    }

    for (index = 0u; index < worker_count; ++index) {
        if (threads[index] == NULL) {
            continue;
        }

        (void)WaitForSingleObject(threads[index], INFINITE);
        CloseHandle(threads[index]);
        threads[index] = NULL;
        AkDiskNoteWorkerJoined(disk);
    }
}

static void AkDiskJoinAllWorkersInfinite(
    AK_DISK* disk)
{
    AkDiskJoinWorkerArrayInfinite(
        disk,
        disk->ReadWorkerThreads,
        disk->Params.ReadWorkerCount);
    AkDiskJoinWorkerArrayInfinite(
        disk,
        disk->WriteWorkerThreads,
        disk->Params.WriteWorkerCount);

    if (disk->EventWorkerThread != NULL) {
        (void)WaitForSingleObject(disk->EventWorkerThread, INFINITE);
        CloseHandle(disk->EventWorkerThread);
        disk->EventWorkerThread = NULL;
        AkDiskNoteWorkerJoined(disk);
    }
}
#endif

#ifndef NDEBUG
/* 停机收不干净：debug 记录后触发调试断点，release 停在这里不再返回。
   两种构建都不释放仍被 worker 引用的对象。 */
static void AkDiskStopWorkersFatal(
    AK_DISK* disk)
{
    HANDLE never;

    AcquireSRWLockExclusive(&disk->Lock);
    disk->State.LastError = AK_STATUS_TIMEOUT;
    ReleaseSRWLockExclusive(&disk->Lock);

#ifndef NDEBUG
    DebugBreak();
#endif

    /* 调试器继续执行时仍然不能把对象交出去。事件句柄有意不关闭，进程
       退出时由系统回收。 */
    never = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (never != NULL) {
        (void)WaitForSingleObject(never, INFINITE);
    }

    for (;;) {
        Sleep(60000u);
    }
}
#endif
