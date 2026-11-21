#include "probe.h"
#include <string.h>
#include <stdio.h>

static void PrintDriverProtocolFailure(Runtime* runtime, const YUMEDISK_WRITE_BATCH_RESULT& result)
{
    if (result.AckFailureCount == 0) {
        return;
    }

    runtime->Errors.fetch_add(1, std::memory_order_relaxed);
    wprintf(
        L"write batch rejected %lu acks status=0x%08lX\n",
        static_cast<unsigned long>(result.AckFailureCount),
        static_cast<unsigned long>(result.AckFailureStatus));
}

bool PostWriteBatch(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    if (!ShouldPost(runtime)) {
        return true;
    }

    const UINT32 ackCount = static_cast<UINT32>(operation->WritePending.size());
    const ULONG payloadLength = static_cast<ULONG>(
        YUMEDISK_WRITE_BATCH_REQUEST_SIZE(ackCount));
    BuildMessage(
        operation->Request,
        YumeDiskCommandWriteBatch,
        runtime->SessionId,
        runtime->NextTxId.fetch_add(1, std::memory_order_relaxed),
        kTargetId,
        payloadLength);

    auto* batch = reinterpret_cast<PYUMEDISK_WRITE_BATCH>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->Request.data())->Payload);
    batch->KernelVa = 0;
    batch->Capacity = 0;
    batch->SlotCount = kBatchSlots;
    batch->SlotCapacity = kWriteSlotCapacity;
    batch->GroupId = operation->GroupId;
    batch->AckCount = ackCount;
    if (ackCount != 0) {
        memcpy(
            batch + 1,
            operation->WritePending.data(),
            static_cast<size_t>(ackCount) * sizeof(YUMEDISK_WRITE_ACK_RANGE));
    }

    auto* result = reinterpret_cast<PYUMEDISK_WRITE_BATCH_RESULT>(operation->Output.data());
    result->FilledCount = 0;
    result->PendingWriteCount = 0;
    result->AckFailureCount = 0;
    result->AckFailureStatus = 0;
    operation->PostedSlotCount = kBatchSlots;

    operation->Posted.store(true, std::memory_order_release);
    if (!BeginIoctl(operation)) {
        operation->Posted.store(false, std::memory_order_release);
        return false;
    }

    operation->WritePending.clear();
    return true;
}

static bool IsWriteSlotHeaderValid(
    const YUMEDISK_WRITE_SLOT_HEADER* header,
    UINT64* outOffset)
{
    if (header->EventId == 0 ||
        header->TargetId != kTargetId ||
        header->TotalSeq == 0 ||
        header->Seq >= header->TotalSeq ||
        header->DataLength > kMaximumTransfer ||
        (header->DataLength % kSectorSize) != 0 ||
        (header->ByteOffsetInWrite % kSectorSize) != 0 ||
        static_cast<UINT64>(YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) + header->DataLength >
            kWriteSlotCapacity) {
        return false;
    }

    const UINT64 byteOffset = header->Lba * kSectorSize;
    if (byteOffset > kBackingSize ||
        header->DataLength > kBackingSize - byteOffset) {
        return false;
    }

    *outOffset = byteOffset;
    return true;
}

bool HandleWriteBatchCompletion(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    auto* result = reinterpret_cast<PYUMEDISK_WRITE_BATCH_RESULT>(operation->Output.data());
    PrintDriverProtocolFailure(runtime, *result);

    UINT32 filledCount = result->FilledCount;
    if (filledCount > operation->PostedSlotCount) {
        runtime->Errors.fetch_add(1, std::memory_order_relaxed);
        filledCount = operation->PostedSlotCount;
    }
    if (filledCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS) {
        runtime->Errors.fetch_add(1, std::memory_order_relaxed);
        filledCount = YUMEDISK_WRITE_BATCH_MAX_SLOTS;
    }

    operation->WritePending.clear();
    operation->WritePending.reserve(filledCount);
    for (UINT32 index = 0; index < filledCount; ++index) {
        auto* header = reinterpret_cast<const YUMEDISK_WRITE_SLOT_HEADER*>(
            operation->Output.data() + YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
            static_cast<size_t>(index) * kWriteSlotCapacity);
        YUMEDISK_WRITE_ACK_RANGE ackRange{};
        UINT64 byteOffset = 0;

        ackRange.EventId = header->EventId;
        ackRange.SeqBase = header->Seq;
        ackRange.SeqCount = 1;
        if (IsWriteSlotHeaderValid(header, &byteOffset)) {
            // The payload stays in the slot until the next write post settles
            // this ack, so the miniport copies it straight into media.
            ackRange.IoStatus = 0;
            ackRange.Flags = YUMEDISK_WRITE_ACK_FLAG_DIRECT;
            ackRange.SourceVa = static_cast<UINT64>(reinterpret_cast<ULONG_PTR>(
                reinterpret_cast<const unsigned char*>(header) +
                YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE));
            ackRange.MediaVa = static_cast<UINT64>(
                reinterpret_cast<ULONG_PTR>(runtime->Backing + byteOffset));
            ackRange.DataLength = header->DataLength;
            runtime->WriteSlots.fetch_add(1, std::memory_order_relaxed);
            runtime->WriteBytes.fetch_add(header->DataLength, std::memory_order_relaxed);
        } else {
            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            ackRange.IoStatus = kStatusInvalidParameter;
        }

        operation->WritePending.push_back(ackRange);
    }

    return PostWriteBatch(operation);
}

// Sends the acks a write worker built but could not post, one standalone
// write-commit batch per worker. Only the shutdown path uses the standalone
// command; the steady state carries these acks on the next write batch.
void FlushWriteCommit(Runtime* runtime)
{
    for (const auto& operation : runtime->Operations) {
        if (operation->State != OperationState::WriteBatch ||
            operation->WritePending.empty()) {
            continue;
        }

        size_t offset = 0;
        while (offset < operation->WritePending.size()) {
            const size_t chunk = (operation->WritePending.size() - offset >
                                  YUMEDISK_WRITE_ACK_MAX_RANGES)
                ? YUMEDISK_WRITE_ACK_MAX_RANGES
                : operation->WritePending.size() - offset;
            std::vector<unsigned char> message;
            BuildMessage(
                message,
                YumeDiskCommandWriteAckBatch,
                runtime->SessionId,
                0,
                kTargetId,
                static_cast<ULONG>(YUMEDISK_WRITE_ACK_BATCH_SIZE(chunk)));
            auto* batch = reinterpret_cast<PYUMEDISK_WRITE_ACK_BATCH>(
                reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
            batch->RangeCount = static_cast<UINT32>(chunk);
            batch->Reserved = 0;
            memcpy(
                batch->Ranges,
                operation->WritePending.data() + offset,
                chunk * sizeof(YUMEDISK_WRITE_ACK_RANGE));

            if (!SendManagementCommand(runtime->Control, message) ||
                reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status < 0) {
                fwprintf(stderr, L"shutdown write flush failed: %lu\n", GetLastError());
                break;
            }

            offset += chunk;
        }

        operation->WritePending.clear();
    }
}
