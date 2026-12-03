#include "disk/read/batch/batch.h"

#include "disk/state/state.h"

static AK_STATUS AkDiskValidateReadSlotEvent(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record)
{
    UINT64 bytes_from_blocks;

    if ((event_record == NULL) || (event_record->EventId == 0ull)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    if (event_record->TargetId != disk->Params.TargetId) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    if ((event_record->DataLength != 0u) &&
        ((event_record->DataLength % disk->Params.SectorSize) != 0u)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    bytes_from_blocks =
        (UINT64)event_record->BlockCount * (UINT64)disk->Params.SectorSize;
    if ((event_record->BlockCount != 0u) &&
        (bytes_from_blocks != (UINT64)event_record->DataLength)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    return AK_STATUS_SUCCESS;
}

static UINT32 AkDiskReadBatchEventBase(
    UINT32 slot_count)
{
    return (UINT32)(YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        ((UINT64)slot_count * (UINT64)sizeof(YUMEDISK_READ_SLOT_EVENT)));
}

static BYTE* AkDiskReadBatchPayload(
    AK_READ_BATCH_CONTEXT* batch_context,
    UINT32 slot_count)
{
    return batch_context->Buffer + AkDiskReadBatchEventBase(slot_count);
}

static AK_STATUS AkDiskReadBatchBufferSize(
    UINT32 slot_count,
    UINT32 stride,
    UINT32* out_size)
{
    UINT64 size;

    if ((out_size == NULL) || (slot_count == 0u) ||
        (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    size = (UINT64)AkDiskReadBatchEventBase(slot_count) +
        ((UINT64)slot_count * (UINT64)stride);
    if (size > (UINT64)MAXDWORD) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_size = (UINT32)size;
    return AK_STATUS_SUCCESS;
}

/* 某个事件比当前步长更长时整块放大缓冲。此时本批事件已经拷到调用方的局部数组里，
   上一批载荷也已经全部结算完，所以重分配不需要搬任何数据，只需按新步长重算偏移。 */
static AK_STATUS AkDiskReadBatchEnsureStride(
    AK_READ_BATCH_CONTEXT* batch_context,
    UINT32 required_stride)
{
    AK_STATUS status;
    BYTE* new_buffer;
    UINT32 total_capacity;

    if (required_stride <= batch_context->PayloadStride) {
        return AK_STATUS_SUCCESS;
    }

    status = AkDiskReadBatchBufferSize(
        batch_context->SlotCount,
        required_stride,
        &total_capacity);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    new_buffer = (BYTE*)AkAllocZero(total_capacity);
    if (new_buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    AkFree(batch_context->Buffer);
    batch_context->Buffer = new_buffer;
    batch_context->BufferCapacity = total_capacity;
    batch_context->PayloadStride = required_stride;
    return AK_STATUS_SUCCESS;
}

static void AkDiskBuildReadOp(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record,
    AK_READ_OP* read_op)
{
    (void)memset(read_op, 0, sizeof(*read_op));
    read_op->TargetId = disk->Params.TargetId;
    read_op->DiskRuntimeId = disk->State.DiskRuntimeId;
    read_op->EventId = event_record->EventId;
    read_op->Lba = event_record->Lba;
    read_op->OffsetBytes = event_record->Lba * (UINT64)disk->Params.SectorSize;
    read_op->BlockCount = event_record->BlockCount;
    read_op->DataLength = event_record->DataLength;
    read_op->Flags = 0u;
}

static AK_STATUS AkDiskCopyReadData(
    AK_DISK* disk,
    const YUMEDISK_READ_SLOT_EVENT* event_record,
    BYTE* buffer,
    UINT32 buffer_capacity,
    UINT32* out_data_length)
{
    AK_READ_OP read_op;

    if ((event_record == NULL) || (buffer == NULL) || (out_data_length == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    AkDiskBuildReadOp(disk, event_record, &read_op);

    if (event_record->DataLength > buffer_capacity) {
        *out_data_length = 0u;
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_data_length = event_record->DataLength;
    {
        AK_STATUS status;

        if (!AkDiskEnterHostCallback(disk)) {
            *out_data_length = 0u;
            return AK_STATUS_DEVICE_NOT_READY;
        }

        status = disk->DiskOps.read_bytes(
            disk->DiskCtx,
            &read_op,
            buffer,
            out_data_length);
        AkDiskLeaveHostCallback(disk);
        if ((status == AK_STATUS_SUCCESS) &&
            (*out_data_length != event_record->DataLength)) {
            *out_data_length = 0u;
            return AK_STATUS_UNSUCCESSFUL;
        }

        if (status != AK_STATUS_SUCCESS) {
            *out_data_length = 0u;
        }

        return status;
    }
}

AK_STATUS AkDiskInitializeReadBatchContext(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* batch_context,
    UINT32 slot_count,
    UINT32 group_id)
{
    AK_STATUS status;
    UINT32 stride;
    UINT32 capacity;

    (void)memset(batch_context, 0, sizeof(*batch_context));
    batch_context->SlotCount = slot_count;
    batch_context->GroupId = group_id;
    stride = disk->Params.ReadSplitBytes != 0u
        ? disk->Params.ReadSplitBytes
        : disk->Params.SectorSize;

    status = AkDiskReadBatchBufferSize(slot_count, stride, &capacity);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    batch_context->Buffer = (BYTE*)AkAllocZero(capacity);
    if (batch_context->Buffer == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }
    batch_context->BufferCapacity = capacity;
    batch_context->PayloadStride = stride;

    /* 一条命令同时带「上一批最多 64 条 ack」和「本批最多 64 个槽」。 */
    status = AkProtocolMessageAllocate(
        YumeDiskCommandReadBatch,
        (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS),
        (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS),
        &batch_context->RequestBuffer);
    if (status != AK_STATUS_SUCCESS) {
        AkFree(batch_context->Buffer);
        batch_context->Buffer = NULL;
        return status;
    }

    status = AkProtocolAsyncIoInitialize(&batch_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        AkProtocolMessageRelease(&batch_context->RequestBuffer);
        AkFree(batch_context->Buffer);
        batch_context->Buffer = NULL;
        return status;
    }

    return AK_STATUS_SUCCESS;
}

/* 还掉本批 ack 从应用那里借来的媒体租约。只在驱动确实拷过之后调用：投递成功
   一次就够，投不出去的 ack 继续留着租约跟着重试走。 */
void AkDiskReleaseReadSourceLeases(
    AK_DISK* disk,
    AK_READ_BATCH_CONTEXT* batch_context)
{
    if (disk->DiskOps.release_read_sources == NULL) {
        batch_context->DirectAckCount = 0u;
        return;
    }

    if (!AkDiskEnterHostCallback(disk)) {
        /* 停机闸门已关：宿主可能已经在 AkRemoveDisk 返回后释放 disk_ctx，
           这里不能再回调。放弃这批租约（宿主拆除运行时会整体清掉）。 */
        batch_context->DirectAckCount = 0u;
        return;
    }

    disk->DiskOps.release_read_sources(
        disk->DiskCtx,
        batch_context->DirectAckCount);
    AkDiskLeaveHostCallback(disk);
    batch_context->DirectAckCount = 0u;
}

void AkDiskDestroyReadBatchContext(
    AK_READ_BATCH_CONTEXT* batch_context)
{
    AkProtocolAsyncIoDestroy(&batch_context->AsyncIo);
    AkProtocolMessageRelease(&batch_context->RequestBuffer);
    AkFree(batch_context->Buffer);
    batch_context->Buffer = NULL;
    batch_context->BufferCapacity = 0u;
}

/* 投出一批：正文里带上上一批的 ack，同一次调用里把本批的槽挂回微端口。
   batch_context->InflightSlotCount 一直保留到本批结算完，因为 ack 的载荷偏移
   要按「刚完成的这批有几个槽」来算。 */
AK_STATUS AkDiskIssueReadBatchAsync(
    AK_DISK* disk,
    HANDLE control_file,
    UINT64 session_id,
    AK_READ_BATCH_CONTEXT* batch_context,
    const YUMEDISK_READ_BATCH_ACK* ack_records,
    UINT32 ack_count)
{
    AK_STATUS status;
    UINT64 batch_id;
    UINT32 slot_count;
    PYUMEDISK_READ_BATCH_RESULT result;

    if (ack_count > (UINT32)YUMEDISK_READ_BATCH_MAX_ACKS) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    /* 批大小的收缩与增长都在工作线程里决定（见 AkDiskReadWorkerThreadProc），
       这里只读取共享值。收缩由冲刷带回的 EventCount 驱动，增长由完成回投带回的
       PendingReadCount 驱动。 */
    slot_count = (UINT32)disk->ReadBatchSlotCount;
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > batch_context->SlotCount) {
        slot_count = batch_context->SlotCount;
    }

    batch_id = AkSessionAllocateTxId(disk->Session);
    if (batch_id == 0ull) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    status = AkProtocolPrepareReadBatch(
        &batch_context->RequestBuffer,
        session_id,
        disk->Params.TargetId,
        batch_id,
        ack_records,
        ack_count,
        slot_count,
        batch_context->GroupId);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }

    /* RESULT 由驱动覆盖写，这里先清零，事件区不用清：驱动按实际事件数写。 */
    result = (PYUMEDISK_READ_BATCH_RESULT)batch_context->Buffer;
    result->EventCount = 0u;
    result->AckFailureCount = 0u;
    result->AckFailureStatus = 0;

    status = AkProtocolAsyncIoBegin(
        control_file,
        batch_context->RequestBuffer.Message,
        batch_context->RequestBuffer.Size,
        batch_context->Buffer,
        (DWORD)batch_context->BufferCapacity,
        &batch_context->AsyncIo);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsRecoverableSlotStatus(status)) {
            batch_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    /* 直连端点在这次调用里把本批 ack 全结算完了，媒体地址的租约到此为止。 */
    AkDiskReleaseReadSourceLeases(disk, batch_context);

    AkDiskRecordReadSlotPost(disk);
    batch_context->BatchId = batch_id;
    batch_context->InflightSlotCount = slot_count;
    batch_context->Active = TRUE;
    batch_context->RetryTick = 0u;
    return AK_STATUS_SUCCESS;
}

/* 收下一批：把事件拷到局部数组、逐笔 read_bytes 写进本批新布局的载荷区，
   再组装出等量的 ack 交给下一次投递。事件必须先拷出来——放大步长会重分配 Buffer。 */
AK_STATUS AkDiskHandleReadBatchCompletion(
    AK_DISK* disk,
    HANDLE control_file,
    AK_READ_BATCH_CONTEXT* batch_context,
    YUMEDISK_READ_BATCH_ACK ack_records[YUMEDISK_READ_BATCH_MAX_ACKS],
    UINT32* out_ack_count,
    UINT32* out_event_count,
    UINT32* out_pending_count,
    BOOLEAN* out_idle)
{
    AK_STATUS status;
    AK_STATUS event_status;
    DWORD bytes_transferred;
    PYUMEDISK_READ_BATCH_RESULT result;
    YUMEDISK_READ_SLOT_EVENT events[YUMEDISK_READ_BATCH_MAX_SLOTS];
    /* 第一轮校验的结果直接缓存，第二轮不再重复校验同一条事件。 */
    AK_STATUS event_statuses[YUMEDISK_READ_BATCH_MAX_SLOTS];
    UINT32 slot_count;
    UINT32 event_count;
    UINT32 max_length;
    UINT32 index;
    BYTE* payload_base;

    *out_ack_count = 0u;
    *out_event_count = 0u;
    *out_pending_count = 0u;
    *out_idle = FALSE;

    batch_context->Active = FALSE;
    batch_context->BatchId = 0ull;
    batch_context->DirectAckCount = 0u;

    status = AkProtocolAsyncIoFinish(
        control_file,
        &batch_context->AsyncIo,
        &bytes_transferred);
    if (status != AK_STATUS_SUCCESS) {
        if (AkDiskIsStopRequested(disk)) {
            return AK_STATUS_SUCCESS;
        }

        if (AkDiskIsRecoverableSlotStatus(status)) {
            batch_context->RetryTick = AkDiskGetRetryTick();
            return AK_STATUS_SUCCESS;
        }

        return status;
    }

    (void)bytes_transferred;

    if (AkDiskIsStopRequested(disk)) {
        /* 停机后到达的完成整批丢弃：不进宿主回调、不组 ack。盘即将（或已经）
           交给宿主销毁，宿主可能在 AkRemoveDisk 返回后释放 disk_ctx；驱动侧
           拆 target 时会把没结算的读一起收掉。 */
        return AK_STATUS_SUCCESS;
    }

    slot_count = batch_context->InflightSlotCount;
    if ((slot_count == 0u) || (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        return AK_STATUS_UNSUCCESSFUL;
    }

    result = (PYUMEDISK_READ_BATCH_RESULT)batch_context->Buffer;
    if (result->AckFailureCount != 0u) {
        AkDiskRecordProtocolFailure(
            disk,
            (result->AckFailureStatus != 0)
                ? (AK_STATUS)result->AckFailureStatus
                : AK_STATUS_UNSUCCESSFUL);
    }

    *out_pending_count = result->PendingReadCount;

    *out_idle = (BOOLEAN)((result->EventCount & YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE) != 0u);
    event_count = result->EventCount & ~YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE;
    if (event_count > slot_count) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_UNSUCCESSFUL);
        event_count = 0u;
    }

    if (event_count != 0u) {
        (void)memcpy(
            events,
            batch_context->Buffer + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE,
            (size_t)event_count * sizeof(events[0]));
    }

    max_length = 0u;
    for (index = 0u; index < event_count; ++index) {
        event_statuses[index] = AkDiskValidateReadSlotEvent(disk, &events[index]);
        if (event_statuses[index] != AK_STATUS_SUCCESS) {
            AkDiskRecordProtocolFailure(disk, event_statuses[index]);
            continue;
        }

        if (events[index].DataLength > max_length) {
            max_length = events[index].DataLength;
        }
    }

    status = AkDiskReadBatchEnsureStride(batch_context, max_length);
    if (status != AK_STATUS_SUCCESS) {
        /* 放大不了就整批按失败回给驱动，不能让这些读悄悄消失。 */
        AkDiskRecordCommandFailure(disk, status);
        (void)memset(ack_records, 0, (size_t)event_count * sizeof(ack_records[0]));
        for (index = 0u; index < event_count; ++index) {
            ack_records[index].EventId = events[index].EventId;
            ack_records[index].IoStatus = (LONG)status;
        }

        *out_ack_count = event_count;
        *out_event_count = event_count;
        AkDiskRecordReadSlotCompletion(disk);
        return AK_STATUS_SUCCESS;
    }

    /* 载荷区固定排在本上下文缓冲能容纳的最大事件区之后：驱动校验新请求的
       PayloadOffset 下限时用的是新请求的 SlotCount，而新请求的槽数可以在
       [1, SlotCount] 之间浮动（收缩/回升），按最大值布局就永远满足下限。 */
    payload_base = AkDiskReadBatchPayload(batch_context, batch_context->SlotCount);

    for (index = 0u; index < event_count; ++index) {
        YUMEDISK_READ_BATCH_ACK* ack_record;
        UINT32 data_length;

        ack_record = &ack_records[index];
        (void)memset(ack_record, 0, sizeof(*ack_record));
        ack_record->EventId = events[index].EventId;
        ack_record->PayloadOffset =
            (UINT32)(ULONG_PTR)(payload_base - batch_context->Buffer) +
            (index * batch_context->PayloadStride);
        ack_record->IoStatus = (LONG)AK_STATUS_SUCCESS;

        event_status = event_statuses[index];
        if (event_status != AK_STATUS_SUCCESS) {
            ack_record->IoStatus = (LONG)event_status;
            continue;
        }

        /* 先问应用能不能直接给出媒体地址：直连端点跑在应用线程上，驱动结算
           这条 ack 时直接从媒体拷进 SRB，应用侧这一份 1 MiB 拷贝就省了。
           给不出来（staging 覆盖层压着这段、或媒体不暴露缓冲）才回落到拷贝。 */
        if ((disk->DiskOps.read_source != NULL) &&
            (events[index].DataLength != 0u)) {
            const void* source = NULL;
            UINT32 source_length = 0u;
            AK_READ_OP read_op;

            AkDiskBuildReadOp(disk, &events[index], &read_op);
            if (AkDiskEnterHostCallback(disk)) {
                event_status = disk->DiskOps.read_source(
                    disk->DiskCtx,
                    &read_op,
                    &source,
                    &source_length);
                AkDiskLeaveHostCallback(disk);
            } else {
                /* 停机闸门已关：当作不支持直连，走（同样受闸门约束的）拷贝。 */
                event_status = AK_STATUS_NOT_SUPPORTED;
            }
            if ((event_status == AK_STATUS_SUCCESS) &&
                (source != NULL) &&
                (source_length == events[index].DataLength)) {
                ack_record->PayloadVa = (UINT64)(ULONG_PTR)source;
                ack_record->DataLength = source_length;
                ack_record->IoStatus = (LONG)AK_STATUS_SUCCESS;
                batch_context->DirectAckCount += 1u;
                continue;
            }
        }

        data_length = 0u;
        event_status = AkDiskCopyReadData(
            disk,
            &events[index],
            payload_base + ((size_t)index * batch_context->PayloadStride),
            batch_context->PayloadStride,
            &data_length);
        ack_record->IoStatus = (LONG)event_status;
        ack_record->DataLength = (event_status == AK_STATUS_SUCCESS) ? data_length : 0u;
    }

    *out_ack_count = event_count;
    *out_event_count = event_count;
    AkDiskRecordReadSlotCompletion(disk);
    return AK_STATUS_SUCCESS;
}

/* 收缩由「超时冲刷带回了比本批槽数更少的事件」证明：这个配置的批比真实并发
   大，攒不满，每笔读都在等一个永远不来的槽。收缩本身不设回升冷却——冷却放在
   回升侧，否则每个 worker 的 10 ms 冲刷都会把冷却不断续期，稳定并发下批大小
   会被永久卡在最后一次收缩到的值。 */
void AkDiskShrinkReadBatchSlots(
    AK_DISK* disk,
    UINT32 observed_slot_count)
{
    LONG desired;
    LONG current;

    if (observed_slot_count == 0u) {
        return;
    }

    desired = (LONG)((observed_slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS)
        ? (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS
        : observed_slot_count);

    current = disk->ReadBatchSlotCount;
    while ((current > desired) &&
           (InterlockedCompareExchange(&disk->ReadBatchSlotCount, desired, current) != current)) {
        current = disk->ReadBatchSlotCount;
    }
}

/* 回升跟随驱动回报的「还没发出去的排队读」：一批填满时还有 pending 笔在等，
   说明批大小小于真实并发；按每 worker 分到的积压一次补齐，而不是每次只加一格
   （QD64 从 1 格涨到 8 格按一格/0.5 s 要 3.5 s，10 s 的测试窗口根本走不到）。
   pending 少于 worker 数时不回升：并发真的只有 1 时多给一格就是一次完整的
   10 ms 超时等待，这是 Q1 在 1/2 格之间来回跳的原因。上限是本 worker 分配
   缓冲时用的最大槽数，所以回升不会改变缓冲大小和载荷布局。 */
void AkDiskGrowReadBatchSlots(
    AK_DISK* disk,
    LONG cap,
    UINT32 pending_count)
{
    UINT32 workers;
    UINT32 backlog_per_worker;
    LONG current;
    LONG desired;
    LONG previous;
    UINT64 now;

    if ((cap <= 0) || (pending_count == 0u)) {
        return;
    }

    workers = (UINT32)disk->Params.ReadWorkerCount;
    if (workers == 0u) {
        workers = 1u;
    }

    /* 每个 worker 都能分到至少一笔排队读，才是真积压；单个瞬时多出来的读
       不构成放大批大小的理由。 */
    if (pending_count < workers) {
        return;
    }

    backlog_per_worker = (pending_count + workers - 1u) / workers;

    /* 多个 worker 会同时看到同一份积压；一次补齐之后让别的 worker 在下一个
       窗口再评估，避免各自把同一份 pending 加一遍。 */
    now = AkDiskTimerTicks();
    if (now < (UINT64)disk->ReadBatchGrowTick) {
        return;
    }

    current = disk->ReadBatchSlotCount;
    if ((current <= 0) || (current >= cap)) {
        return;
    }

    desired = current + (LONG)backlog_per_worker;
    if (desired > cap) {
        desired = cap;
    }

    previous = InterlockedCompareExchange(&disk->ReadBatchSlotCount, desired, current);
    if (previous == current) {
        InterlockedExchange64(
            &disk->ReadBatchGrowTick,
            (LONG64)(now + (AkDiskTimerTicksPerSecond() / 100u)));
    }
}

/* 一副 target 上一个窗口内只值得冲刷一次：冲刷会完成该 target 上所有未满批，
   空闲 worker 再各发一条，只是把同步控制命令堆到那条也要完成批的存储栈线程上。 */
BOOLEAN AkDiskTryClaimReadFlush(
    AK_DISK* disk)
{
    UINT64 now;
    UINT64 interval;
    LONG64 previous;

    now = AkDiskTimerTicks();
    interval = (AkDiskTimerTicksPerSecond() / 1000u) * (UINT64)AK_DISK_SLOT_ENGINE_POLL_MS;

    for (;;) {
        previous = disk->ReadFlushTick;
        if ((previous != 0) && (now < ((UINT64)previous + interval))) {
            return FALSE;
        }
        if (InterlockedCompareExchange64(&disk->ReadFlushTick, (LONG64)now, previous) == previous) {
            return TRUE;
        }
    }
}

LONG AkDiskInitialReadBatchSlots(
    const AK_DISK_PARAMS* params)
{
    UINT32 slot_count;

    slot_count = AkDiskCeilDivU32(params->QueueDepth, params->ReadWorkerCount);
    if (slot_count == 0u) {
        slot_count = 1u;
    }
    if (slot_count > (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS) {
        slot_count = (UINT32)YUMEDISK_READ_BATCH_MAX_SLOTS;
    }

    return (LONG)slot_count;
}

/* 建盘时先按「常见并发」起步，而不是直接按 QueueDepth 配满。批大小决定一个
   worker 一次能收几笔读：QueueDepth 是设备上限，实际 offered depth 常常只有
   32（CrystalDiskMark 的 Q32T1 就是），按 96 配出来每批只等到 1/3 就超时冲刷，
   往返成本按小批摊不出去。起点压到 8 之后，Q32 + 4 worker 每批正好 8 笔；
   真到了 QD96，每批填满且驱动回报还有排队读，AIMD 会一路加回 QueueDepth 允许
   的上限（见 AkDiskGrowReadBatchSlots）。 */
#define AK_READ_BATCH_INITIAL_MAX_SLOTS 8u

LONG AkDiskInitialReadBatchActiveSlots(
    const AK_DISK_PARAMS* params)
{
    LONG capacity;

    capacity = AkDiskInitialReadBatchSlots(params);
    if (capacity > (LONG)AK_READ_BATCH_INITIAL_MAX_SLOTS) {
        return (LONG)AK_READ_BATCH_INITIAL_MAX_SLOTS;
    }

    return capacity;
}
