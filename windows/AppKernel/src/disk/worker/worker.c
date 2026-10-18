#include "disk/worker/worker.h"

#include "disk/event/event.h"
#include "disk/read/worker/worker.h"
#include "disk/write/ack/ack.h"
#include "disk/write/worker/worker.h"

static void AkDiskFreeWorkerArrays(
    AK_DISK* disk);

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

AK_STATUS AkDiskStartWorkers(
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

void AkDiskSignalWorkerStop(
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

void AkDiskStopWorkers(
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
