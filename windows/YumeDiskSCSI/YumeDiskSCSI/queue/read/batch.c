#include "batch.h"

#include "read.h"
#include "..\internal.h"
#include "..\..\core\memory.h"

/* Diagnostic clock for the ack/register split below. */
static
UINT64
DiskReadBatchProbeTicks(
    VOID
)
{
    return (UINT64)KeQueryPerformanceCounter(NULL).QuadPart;
}

/* One read worker round trip. The acks settle the batch the worker got events
   for, the slots post the next one; both halves travel in one control request
   so the submit round trip and the completion callback are paid per batch
   instead of per read. Acks are settled first: their payloads alias the same
   output buffer that the new slots' events will be written into, and settling
   dries the old payload area before the next round overwrites it. */
NTSTATUS
DiskHandleReadBatchIoctl(
    _In_ PVOID DeviceExtension,
    _In_ const YUME_SLOT_OWNER* Owner,
    _Inout_ PYUMEDISK_MESSAGE Message
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    PYUMEDISK_READ_BATCH request;
    PYUMEDISK_READ_BATCH_ACK acks;
    PYUMEDISK_READ_BATCH_RESULT result;
    ULONG payloadOffsetFloor;
    ULONG failureCount;
    NTSTATUS firstFailure;
    ULONG index;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (Message->Header.TargetId >= extension->MaxTargets ||
        !DiskIsUsableTargetId(Message->Header.TargetId) ||
        Message->Header.PayloadLength < (ULONG)YUMEDISK_READ_BATCH_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_READ_BATCH)Message->Payload;
    if (request->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS ||
        request->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS ||
        Message->Header.PayloadLength < (ULONG)YUMEDISK_READ_BATCH_SIZE(request->AckCount) ||
        request->KernelVa == 0ull) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadOffsetFloor =
        YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        (request->SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
    if (request->Capacity < payloadOffsetFloor) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    disk = &extension->Disk[Message->Header.TargetId];
    acks = (PYUMEDISK_READ_BATCH_ACK)(request + 1);
    result = (PYUMEDISK_READ_BATCH_RESULT)(ULONG_PTR)request->KernelVa;
    failureCount = 0;
    firstFailure = STATUS_SUCCESS;

    {
    UINT64 ackStart = DiskReadBatchProbeTicks();

    for (index = 0; index < request->AckCount; ++index) {
        PYUMEDISK_READ_BATCH_ACK ack;
        NTSTATUS ackStatus;
        UINT64 payloadVa;

        ack = &acks[index];
        ackStatus = STATUS_SUCCESS;
        payloadVa = 0ull;
        if (ack->EventId == 0) {
            ackStatus = STATUS_INVALID_PARAMETER;
        } else if (ack->DataLength != 0) {
            if (ack->PayloadVa != 0ull) {
                /* The app kept the media bytes in place for this ack; copy
                   straight from them. Only reachable on this thread, which is
                   the app's, so the address is as trustworthy as KernelVa. */
                payloadVa = ack->PayloadVa;
            } else if (ack->PayloadOffset < payloadOffsetFloor ||
                ack->PayloadOffset > request->Capacity ||
                ack->DataLength > request->Capacity - ack->PayloadOffset) {
                ackStatus = STATUS_INVALID_PARAMETER;
            } else {
                payloadVa = request->KernelVa + ack->PayloadOffset;
            }
        }

        if (NT_SUCCESS(ackStatus)) {
            ackStatus = DiskApplyReadAck(
                DeviceExtension,
                Message->Header.TargetId,
                ack->EventId,
                (NTSTATUS)ack->IoStatus,
                ack->DataLength,
                payloadVa);
        }

        if (!NT_SUCCESS(ackStatus)) {
            if (failureCount == 0) {
                firstFailure = ackStatus;
            }
            failureCount++;
        }
    }

    if (ackStart != 0ull) {
        InterlockedAdd64(
            &extension->DebugReadAckTicks,
            (LONG64)(DiskReadBatchProbeTicks() - ackStart));
        InterlockedIncrement64(&extension->DebugReadAckSamples);
    }
    }

    result->EventCount = 0;
    result->AckFailureCount = failureCount;
    result->AckFailureStatus = firstFailure;
    result->PendingReadCount = 0;

    if (request->SlotCount == 0) {
        DiskFlushReadBatches(DeviceExtension, (UCHAR)Message->Header.TargetId);
        return STATUS_SUCCESS;
    }

    if (Message->Header.TxId == 0ull) {
        return STATUS_INVALID_PARAMETER;
    }

    {
        PYUME_READ_BATCH batch;
        KIRQL oldIrql;
        UINT64 registerStart = DiskReadBatchProbeTicks();

        batch = (PYUME_READ_BATCH)DiskAlloc(sizeof(*batch));
        if (batch == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        RtlZeroMemory(batch, sizeof(*batch));
        batch->Owner = *Owner;
        batch->BatchId = Message->Header.TxId;
        batch->ResultVa = request->KernelVa;
        batch->ResultCapacity = request->Capacity;
        batch->SlotCount = request->SlotCount;
        batch->NextSlot = 0;
        batch->GroupId = request->GroupId;

        KeAcquireSpinLock(&disk->Queue.ReadQueueLock, &oldIrql);
        InsertTailList(&disk->Queue.PostedReadBatches, &batch->Link);
        disk->Queue.PostedReadSlotCount += batch->SlotCount;
        KeReleaseSpinLock(&disk->Queue.ReadQueueLock, oldIrql);

        DiskTickProgress(extension);
        DiskDrainReadSlots(DeviceExtension, (UCHAR)Message->Header.TargetId, YumeReadPairSourceRegister);
        DiskCompleteIdleReadBatch(
            DeviceExtension,
            (UCHAR)Message->Header.TargetId,
            Message->Header.TxId);
        InterlockedAdd64(
            &extension->DebugReadRegisterTicks,
            (LONG64)(DiskReadBatchProbeTicks() - registerStart));
        InterlockedIncrement64(&extension->DebugReadRegisterSamples);
    }

    return STATUS_PENDING;
}
