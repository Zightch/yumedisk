#include "probe.h"
#include <string.h>
#include <stdio.h>

static void PrintDriverProtocolFailure(Runtime* runtime, const YUMEDISK_READ_BATCH_RESULT& result)
{
    if (result.AckFailureCount == 0) {
        return;
    }

    runtime->Errors.fetch_add(1, std::memory_order_relaxed);
    wprintf(
        L"read batch rejected %lu acks status=0x%08lX\n",
        static_cast<unsigned long>(result.AckFailureCount),
        static_cast<unsigned long>(result.AckFailureStatus));
}

bool PostReadBatch(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    if (!ShouldPost(runtime)) {
        return true;
    }
    /* The page path serves reads inside the miniport. Posting a read batch
       there would only come back idle, so it is never posted. */
    if (runtime->Path == ProbePath::Page) {
        return true;
    }

    const UINT32 ackCount = static_cast<UINT32>(operation->ReadPending.size());
    /* 一个 READ SRB 对应一个读事件；驱动只在提交新批时退休带事件的空闲
       读批，因此每个读批只放一个槽，避免系统枚举时单独一笔读永远等不到
       批满。 */
    const UINT32 slotCount = 1;
    const ULONG payloadLength = static_cast<ULONG>(YUMEDISK_READ_BATCH_SIZE(ackCount));
    BuildMessage(
        operation->Request,
        YumeDiskCommandReadBatch,
        runtime->SessionId,
        runtime->NextTxId.fetch_add(1, std::memory_order_relaxed),
        kDiskHandle,
        payloadLength);

    auto* batch = reinterpret_cast<PYUMEDISK_READ_BATCH>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->Request.data())->Payload);
    batch->KernelVa = 0;
    batch->Capacity = 0;
    batch->AckCount = ackCount;
    batch->SlotCount = slotCount;
    batch->GroupId = operation->GroupId;
    if (ackCount != 0) {
        memcpy(
            batch + 1,
            operation->ReadPending.data(),
            static_cast<size_t>(ackCount) * sizeof(YUMEDISK_READ_BATCH_ACK));
    }

    auto* result = reinterpret_cast<PYUMEDISK_READ_BATCH_RESULT>(operation->Output.data());
    result->EventCount = 0;
    result->AckFailureCount = 0;
    result->AckFailureStatus = 0;
    result->PendingReadCount = 0;
    operation->PostedSlotCount = slotCount;

    operation->Posted.store(true, std::memory_order_release);
    if (!BeginIoctl(operation)) {
        operation->Posted.store(false, std::memory_order_release);
        return false;
    }

    operation->ReadPending.clear();
    return true;
}

static bool IsReadEventValid(
    const YUMEDISK_READ_SLOT_EVENT& eventRecord,
    UINT64* outOffset)
{
    if (eventRecord.EventId == 0 ||
        eventRecord.DiskHandle != kDiskHandle ||
        eventRecord.DataLength > kMaximumTransfer ||
        (eventRecord.DataLength != 0 &&
         (eventRecord.DataLength % kSectorSize) != 0)) {
        return false;
    }

    if (eventRecord.BlockCount != 0 &&
        (static_cast<UINT64>(eventRecord.BlockCount) * kSectorSize) !=
            static_cast<UINT64>(eventRecord.DataLength)) {
        return false;
    }

    const UINT64 byteOffset = eventRecord.Lba * kSectorSize;
    if (byteOffset > kBackingSize ||
        eventRecord.DataLength > kBackingSize - byteOffset) {
        return false;
    }

    *outOffset = byteOffset;
    return true;
}

bool HandleReadBatchCompletion(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    auto* result = reinterpret_cast<PYUMEDISK_READ_BATCH_RESULT>(operation->Output.data());
    PrintDriverProtocolFailure(runtime, *result);

    UINT32 eventCount = result->EventCount & ~YUMEDISK_READ_BATCH_RESULT_FLAG_IDLE;
    if (eventCount > operation->PostedSlotCount ||
        eventCount > YUMEDISK_READ_BATCH_MAX_SLOTS) {
        runtime->Errors.fetch_add(1, std::memory_order_relaxed);
        eventCount = 0;
    }

    YUMEDISK_READ_SLOT_EVENT events[YUMEDISK_READ_BATCH_MAX_SLOTS];
    if (eventCount != 0) {
        memcpy(
            events,
            operation->Output.data() + YUMEDISK_READ_BATCH_EVENT_BASE_SIZE,
            static_cast<size_t>(eventCount) * sizeof(events[0]));
    }

    operation->ReadPending.clear();
    operation->ReadPending.reserve(eventCount);
    for (UINT32 index = 0; index < eventCount; ++index) {
        YUMEDISK_READ_BATCH_ACK ackRecord{};
        UINT64 byteOffset = 0;

        ackRecord.EventId = events[index].EventId;
        if (IsReadEventValid(events[index], &byteOffset)) {
            ackRecord.IoStatus = 0;
            ackRecord.DataLength = events[index].DataLength;
            if (events[index].DataLength != 0) {
                // The backing buffer stays stable until this ack is settled,
                // so the miniport copies straight from it into the SRB.
                ackRecord.PayloadVa = static_cast<UINT64>(
                    reinterpret_cast<ULONG_PTR>(runtime->Backing + byteOffset));
            }
            runtime->ReadEvents.fetch_add(1, std::memory_order_relaxed);
            runtime->ReadBytes.fetch_add(events[index].DataLength, std::memory_order_relaxed);
        } else {
            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            ackRecord.IoStatus = kStatusInvalidParameter;
            ackRecord.DataLength = 0;
        }

        operation->ReadPending.push_back(ackRecord);
    }

    return PostReadBatch(operation);
}
