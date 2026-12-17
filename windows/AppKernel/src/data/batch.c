#include "data/batch.h"
#include "data/tuning.h"

/* 初次分配和读批扩容共用容量计算。先分配后替换，失败时原缓冲仍然有效。 */
AK_STATUS AkBatchReserve(AK_BATCH_CONTEXT* batch, UINT32 base, UINT64 stride)
{
    UINT64 capacity;
    BYTE* buffer;
    if (stride <= batch->SlotStride) return AK_STATUS_SUCCESS;
    if (stride > MAXDWORD) return AK_STATUS_INVALID_PARAMETER;
    capacity = base + stride * batch->MaxSlotCount;
    if (capacity > MAXDWORD) return AK_STATUS_INVALID_PARAMETER;

    buffer = (BYTE*)AkAllocZero((size_t)capacity);
    if (buffer == NULL) return AK_STATUS_INSUFFICIENT_RESOURCES;
    AkFree(batch->Buffer);
    batch->Buffer = buffer;
    batch->BufferCapacity = (UINT32)capacity;
    batch->SlotStride = (UINT32)stride;
    return AK_STATUS_SUCCESS;
}

/* 读写均在携带 ACK 的批完成后归还。未投出的租约由退出路径归还。 */
void AkBatchReleaseLeases(AK_DISK* disk, AK_BATCH_CONTEXT* batch,
    VOID (AK_CALL* release)(void*, UINT32))
{
    UINT32 count = batch->DirectLeaseCount;
    if (count == 0u) return;
    batch->DirectLeaseCount = 0u;
    AkDiskGateEnterMustRun(disk);
    release(disk->DiskCtx, count);
    AkDiskGateLeave(disk);
}

/* 失败由建盘回滚统一释放，包括未启动线程的上下文。 */
AK_STATUS AkBatchInitialize(AK_BATCH_CONTEXT* batch, UINT32 worker_index,
    UINT32 slot_count, UINT64 stride, UINT32 base, ULONG request_capacity)
{
    AK_STATUS status;
    if (slot_count == 0 || stride == 0) return AK_STATUS_INVALID_PARAMETER;
    batch->MaxSlotCount = slot_count;
    status = AkBatchReserve(batch, base, stride);
    if (status != AK_STATUS_SUCCESS) return status;
    batch->GroupId = worker_index + 1u;
    status = AkProtocolMessageAllocate(request_capacity, &batch->Request);
    if (status != AK_STATUS_SUCCESS) {
        return status;
    }
    return AkProtocolAsyncIoInitialize(&batch->Async);
}

void AkBatchDestroy(AK_BATCH_CONTEXT* batch)
{
    AkProtocolAsyncIoDestroy(&batch->Async);
    AkProtocolMessageRelease(&batch->Request);
    AkFree(batch->Buffer);
    ZeroMemory(batch, sizeof(*batch));
}

AK_STATUS AkBatchSubmit(AK_BATCH_CONTEXT* batch, HANDLE file, AK_SESSION* session, DWORD output_size)
{
    AK_STATUS status = AkProtocolAsyncIoBegin(
        file, &batch->Request, batch->Buffer, output_size, &batch->Async);
    if (status == AK_STATUS_SUCCESS) {
        batch->PostedBytes = output_size;
        batch->RetryTick = 0ull;
        batch->AckCount = 0u;
    } else if (AkSessionIsRunning(session) && AkStatusIsRetryable(status)) {
        batch->RetryTick = AkTickMs() + AK_SLOT_POLL_MS;
        return AK_STATUS_SUCCESS;
    }
    return status;
}

/* KMDF completes with the mapped size. Counts inside the result select the valid slots. */
AK_STATUS AkBatchFinish(AK_DISK* disk, AK_BATCH_CONTEXT* batch, HANDLE file)
{
    DWORD returned = 0;
    AK_STATUS status = AkProtocolAsyncIoFinish(file, &batch->Async, &returned);
    if (status == AK_STATUS_SUCCESS && returned != batch->PostedBytes) {
        AkDiskRecordProtocolFailure(disk, AK_STATUS_UNSUCCESSFUL);
        return AK_STATUS_UNSUCCESSFUL;
    }
    return status;
}
