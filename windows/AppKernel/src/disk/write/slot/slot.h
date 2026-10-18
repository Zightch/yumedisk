#pragma once

#include "disk/internal.h"

#include "disk/write/ack/ack.h"

typedef struct AK_WRITE_SLOT_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    BYTE* SlotBuffer;
    UINT32 SlotBufferCapacity;
    UINT64 SlotId;
    DWORD RetryTick;
    BOOLEAN Active;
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
    BOOLEAN* out_drained);
