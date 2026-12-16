#pragma once

#include "data/batch.h"

#define AK_WRITE_WORKER_BATCH_COUNT 2u
#define AK_WRITE_WORKER_SMALL_INDEX 0u
#define AK_WRITE_WORKER_LARGE_INDEX 1u

struct AK_WRITE_WORKER {
    AK_DISK* Disk;
    HANDLE Thread;
    AK_BATCH_CONTEXT Batches[AK_WRITE_WORKER_BATCH_COUNT];
    /* StopRequest 顺序栅栏：worker 在完成一轮结果处理后应答的代次。 */
    volatile LONG DrainAckedGeneration;
    volatile LONG Finished; /* No more results can arrive after final settlement. */
};

AK_STATUS AkWritePlaneStart(
    AK_DISK* disk);

void AkWritePlaneJoin(
    AK_DISK* disk);

/* 交付 StopRequest 前，等待写 worker 处理本轮可见的批结果。 */
BOOLEAN AkDiskWritePlaneDrainCompleted(AK_DISK* disk, UINT64 deadline);

/* KMDF and AK both use unbiased interrupt time, in 100 ns units. */
static __inline DWORD AkStopRemainingMs(UINT64 deadline)
{
    ULONGLONG now, remaining;
    if (!QueryUnbiasedInterruptTime(&now) || now >= deadline) return 0;
    remaining = (deadline - now - 1u) / 10000u + 1u;
    return remaining < INFINITE ? (DWORD)remaining : INFINITE - 1u;
}
