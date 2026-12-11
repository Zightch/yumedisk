#pragma once

#include "disk/disk.h"

typedef struct AK_READ_BATCH_CONTEXT {
    BYTE* Buffer;
    UINT32 BufferCapacity;
    UINT32 PayloadStride;
    UINT32 SlotCapacity;
    UINT32 GroupId;
    AK_MESSAGE_BUFFER Request;
    AK_ASYNC_IO Async;
    BOOLEAN Active;
    UINT64 BatchId;
    UINT32 InflightSlots;
    UINT32 DirectAckCount;
    UINT64 RetryTick;
    YUMEDISK_READ_BATCH_ACK Acks[YUMEDISK_READ_BATCH_MAX_ACKS];
} AK_READ_BATCH_CONTEXT;

struct AK_READ_WORKER {
    AK_DISK* Disk;
    UINT32 Index;
    HANDLE Thread;
    AK_READ_BATCH_CONTEXT Batch;
    UINT32 AckCount;
    UINT32 PartialFlushStreak;
    DWORD WaitMs;
    LONG64 LastEventTick;
    BOOLEAN ShuttingDown;
    BOOLEAN CancelIssued;
};

AK_STATUS AkReadPlaneStart(
    AK_DISK* disk);

void AkReadPlaneJoin(
    AK_DISK* disk);
