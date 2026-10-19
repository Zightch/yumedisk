#pragma once

#include "disk/internal.h"

/* 一个读 worker 一份批次上下文。Buffer 布局固定为
   [YUMEDISK_READ_BATCH_RESULT][SlotCount x YUMEDISK_READ_SLOT_EVENT][载荷]，
   整块作为 IOCTL 的输出缓冲：一次 MDL 锁定同时服务「本批事件」和「上一批载荷」，
   而请求正文把上一批的 ack 和本批的槽放在一起，所以一笔读只摊到 1/N 次提交往返
   和 1/N 次完成回投。 */
typedef struct AK_READ_BATCH_CONTEXT {
    AK_PROTOCOL_ASYNC_IO AsyncIo;
    AK_PROTOCOL_MESSAGE_BUFFER RequestBuffer;
    BYTE* Buffer;
    UINT32 BufferCapacity;
    /* 每笔读在载荷区里的步长；某笔读更长时整块重分配并放大它。 */
    UINT32 PayloadStride;
    /* 本上下文缓冲能容纳的最大槽数（建盘时的批大小）。 */
    UINT32 SlotCount;
    /* 当前在飞请求申请的槽数，写完 ack 之前一直按它算载荷偏移。 */
    UINT32 InflightSlotCount;
    /* 投递组 = 本 worker 的下标 + 1（0 留给「不分组」）。驱动按组轮转填批，
       所以同一 worker 的两份上下文有同一组号，但只有表头那份在攒事件。 */
    UINT32 GroupId;
    UINT64 BatchId;
    DWORD RetryTick;
    BOOLEAN Active;
    /* 本批 ack 里直接指向媒体内存的笔数：每笔对应应用侧的一个租约，等这批
       ack 真正投出去（驱动在本线程上拷完）之后再还。 */
    UINT32 DirectAckCount;
    /* 临时测量字段：本批投出时刻。 */
    UINT64 PostTick;
} AK_READ_BATCH_CONTEXT;

AK_STATUS AkDiskInitializeReadBatchContext(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* batch_context,
    UINT32 slot_count,
    UINT32 group_id);

void AkDiskReleaseReadSourceLeases(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* batch_context);

void AkDiskDestroyReadBatchContext(
    AK_READ_BATCH_CONTEXT* batch_context);

AK_STATUS AkDiskIssueReadBatchAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_BATCH_CONTEXT* batch_context,
    const YUMEDISK_READ_BATCH_ACK* ack_records,
    UINT32 ack_count,
    UINT64* out_build_ticks,
    UINT64* out_submit_ticks);

AK_STATUS AkDiskHandleReadBatchCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_READ_BATCH_CONTEXT* batch_context,
    YUMEDISK_READ_BATCH_ACK ack_records[YUMEDISK_READ_BATCH_MAX_ACKS],
    UINT32* out_ack_count,
    UINT32* out_event_count,
    UINT32* out_pending_count,
    BOOLEAN* out_idle);

void AkDiskShrinkReadBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count);

void AkDiskGrowReadBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count);

BOOLEAN AkDiskTryClaimReadFlush(
    AK_DISK* disk);

LONG AkDiskInitialReadBatchSlots(
    const AK_DISK_PARAMS* params);

LONG AkDiskInitialReadBatchActiveSlots(
    const AK_DISK_PARAMS* params);
