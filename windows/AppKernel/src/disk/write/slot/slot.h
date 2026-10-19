#pragma once

#include "disk/internal.h"

#include "disk/write/ack/ack.h"

/* One merged write batch: the output buffer is [RESULT][SlotCount slots of
   SlotCapacity], and one post covers up to SlotCount fragments. SlotCount is
   the buffer capacity; the slots actually posted are sized per round by the
   caller (WriteBatchSlotCount), so AIMD never reallocates. */
typedef struct AK_WRITE_BATCH_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    BYTE* Buffer;
    UINT32 BufferCapacity;
    UINT32 SlotCount;
    UINT32 SlotCapacity;
    UINT32 PostedSlotCount;
    UINT32 GroupId;
    UINT64 BatchId;
    DWORD RetryTick;
    BOOLEAN Active;
    UINT64 PostTick;
} AK_WRITE_BATCH_CONTEXT;

AK_STATUS AkDiskInitializeWriteBatchContext(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32 slot_count,
    UINT32 slot_capacity,
    UINT32 group_id);

void AkDiskDestroyWriteBatchContext(
    AK_WRITE_BATCH_CONTEXT* batch_context);

AK_STATUS AkDiskPostWriteBatchAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32 slot_count);

void AkDiskCancelActiveWriteBatch(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* batch_context);

/* Settle one completed batch: stage every filled slot, queue its ack, and
   report how many slots came back and how many writes were still waiting. */
AK_STATUS AkDiskHandleWriteBatchCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32* out_filled_count,
    UINT32* out_pending_count,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks);

void AkDiskShrinkWriteBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count);

void AkDiskGrowWriteBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count);

BOOLEAN AkDiskTryClaimWriteFlush(
    AK_DISK* disk);

LONG AkDiskInitialWriteBatchSlots(
    const AK_DISK_PARAMS* params);

LONG AkDiskInitialWriteBatchActiveSlots(
    const AK_DISK_PARAMS* params);

typedef struct AK_WRITE_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    BYTE* SlotBuffer;
    UINT32 SlotBufferCapacity;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
    /* 临时测量：投递时刻，用来算一次「投槽 -> 驱动填满并完成」的往返。 */
    UINT64 PostTick;
} AK_WRITE_SLOT_CONTEXT;

AK_STATUS AkDiskInitializeWriteSlotContext(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_context,
    UINT32 slot_capacity);

void AkDiskDestroyWriteSlotContext(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_context);

AK_STATUS AkDiskPostWriteSlotAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_SLOT_CONTEXT* slot_context);

AK_STATUS AkDiskApplyWriteAckResult(
    AK_DISK* disk,
    const YUMEDISK_WRITE_ACK_RANGE* range,
    AK_STATUS range_status);

void AkDiskCancelActiveWriteSlots(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count);

void AkDiskCloseWriteContexts(
    AK_DISK* disk,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count);

AK_STATUS AkDiskDrainCompletedWritePlane(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_SLOT_CONTEXT* slot_contexts,
    UINT32 slot_count,
    AK_WRITE_ACK_FLUSH_CONTEXT* ack_context,
    BOOLEAN* out_drained,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks,
    UINT32* out_completed_count);
