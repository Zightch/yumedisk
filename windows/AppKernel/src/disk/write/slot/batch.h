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
    /* Acks of the slots this context staged since its last post. They ride on
       the next WriteBatch of this context (the driver settles them before it
       posts the new slots), which keeps the ack off a separate command and a
       separate thread. Only this context's worker thread touches them. */
    YUMEDISK_WRITE_ACK_RANGE Acks[YUMEDISK_WRITE_BATCH_MAX_ACKS];
    UINT32 AckCount;
    /* How many of `Acks` are direct-copy acks and how many of those the post
       currently in flight carries. The host holds those media ranges against
       read source leases until the post completes and the miniport has copied
       them, so the count is handed back in AkDiskHandleWriteBatchCompletion. */
    UINT32 AckDirectCount;
    UINT32 PostedDirectCount;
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

void AkDiskReleaseWriteBatchTargets(
    AK_DISK* disk,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    BOOLEAN include_staged);

void AkDiskCancelActiveWriteBatch(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_WRITE_BATCH_CONTEXT* batch_context);

/* Settle one completed batch: stage every filled slot, finalize the write event
   it belongs to, and leave its ack in the context for the next post. Reports how
   many slots came back and how many writes were still waiting. */
AK_STATUS AkDiskHandleWriteBatchCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_WRITE_BATCH_CONTEXT* batch_context,
    UINT32* out_filled_count,
    UINT32* out_pending_count,
    UINT64* out_rt_ticks,
    UINT64* out_stage_ticks);
