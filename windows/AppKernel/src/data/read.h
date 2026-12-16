#pragma once

#include "data/batch.h"

struct AK_READ_WORKER {
    AK_DISK* Disk;
    HANDLE Thread;
    AK_BATCH_CONTEXT Batch;
};

static inline UINT32 AkReadPayloadBase(UINT32 slot_count)
{
    return (UINT32)(
        YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        ((UINT64)slot_count * (UINT64)sizeof(YUMEDISK_READ_SLOT_EVENT)));
}

/* 事件区始终按最大槽数预留。收缩时仍须覆盖上一批拷贝 ACK 的旧载荷，
   DIRECT 源和无数据的 ACK 不占输出缓冲区。 */
static inline UINT32 AkReadOutputSize(AK_BATCH_CONTEXT* batch, UINT32 slots)
{
    const YUMEDISK_READ_BATCH_ACK* acks = AkProtocolReadAcks(&batch->Request);
    UINT64 required = AkReadPayloadBase(batch->MaxSlotCount) + (UINT64)slots * batch->SlotStride;
    UINT32 index;
    for (index = 0; index < batch->AckCount; ++index) {
        const YUMEDISK_READ_BATCH_ACK* ack = &acks[index];
        if (ack->PayloadVa == 0 && ack->DataLength != 0) {
            UINT64 end = (UINT64)ack->PayloadOffset + ack->DataLength;
            if (end > required) {
                required = end;
            }
        }
    }
    return required > batch->BufferCapacity ? batch->BufferCapacity : (UINT32)required;
}

AK_STATUS AkReadPlaneStart(
    AK_DISK* disk);

void AkReadPlaneJoin(
    AK_DISK* disk);
