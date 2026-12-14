#pragma once

#include "disk/disk.h"

#define AK_WRITE_WORKER_BATCH_COUNT 2u
#define AK_WRITE_WORKER_SMALL_INDEX 0u
#define AK_WRITE_WORKER_LARGE_INDEX 1u

typedef struct AK_WRITE_BATCH_CONTEXT {
    BYTE* Buffer;
    UINT32 BufferCapacity;
    UINT32 SlotCount;
    UINT32 SlotCapacity;
    UINT32 GroupId;
    AK_MESSAGE_BUFFER Request;
    AK_ASYNC_IO Async;
    BOOLEAN Active;
    UINT64 BatchId;
    UINT32 PostedSlots;
    YUMEDISK_WRITE_ACK_RANGE Acks[YUMEDISK_WRITE_BATCH_MAX_ACKS];
    UINT32 AckCount;
    UINT32 AckDirectCount;
    UINT32 PostedDirectCount;
    UINT32 PartialFlushStreak;
    UINT64 RetryTick;
} AK_WRITE_BATCH_CONTEXT;

struct AK_WRITE_WORKER {
    AK_DISK* Disk;
    UINT32 Index;
    HANDLE Thread;
    AK_WRITE_BATCH_CONTEXT Batches[AK_WRITE_WORKER_BATCH_COUNT];
    DWORD WaitMs;
    BOOLEAN ShuttingDown;
    BOOLEAN CancelIssued;
    /* StopRequest 顺序栅栏：worker 在完成一轮结果处理后应答的代次。 */
    volatile LONG DrainAckedGeneration;
};

AK_STATUS AkWritePlaneStart(
    AK_DISK* disk);

void AkWritePlaneJoin(
    AK_DISK* disk);
