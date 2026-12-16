#pragma once

#include "disk/disk.h"

/* 每个上下文只允许一个在途请求。ACK 和 DIRECT 租约跨重试保留。 */
typedef struct AK_BATCH_CONTEXT {
    BYTE* Buffer;
    UINT32 BufferCapacity;
    UINT32 SlotStride; /* 读载荷步长或含头的写槽步长 */
    UINT32 MaxSlotCount;
    UINT32 GroupId;
    AK_MESSAGE_BUFFER Request;
    AK_ASYNC_IO Async;
    UINT32 AckCount;
    UINT32 DirectLeaseCount;
    UINT32 PartialFlushStreak;
    UINT64 RetryTick;
} AK_BATCH_CONTEXT;

AK_STATUS AkBatchInitialize(AK_BATCH_CONTEXT* batch, UINT32 worker_index,
    UINT32 slot_count, UINT64 stride, UINT32 base, ULONG request_capacity);
AK_STATUS AkBatchReserve(AK_BATCH_CONTEXT* batch, UINT32 base, UINT64 stride);
void AkBatchReleaseLeases(AK_DISK* disk, AK_BATCH_CONTEXT* batch,
    VOID (AK_CALL* release)(void*, UINT32));
void AkBatchDestroy(AK_BATCH_CONTEXT* batch);

/* 返回成功时，Async.Active 区分已受理和等待重试。 */
AK_STATUS AkBatchSubmit(AK_BATCH_CONTEXT* batch, HANDLE file, AK_SESSION* session, DWORD output_size);
