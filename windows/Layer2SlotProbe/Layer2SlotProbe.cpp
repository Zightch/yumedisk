#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <atomic>
#include <memory>
#include <vector>

#include "../shared/yumedisk_proto.h"

#pragma comment(lib, "setupapi.lib")

static const GUID kControlGuid = {
    0x72d587ef, 0xab50, 0x490a, {0x9f, 0xf2, 0x90, 0x72, 0xcd, 0xe5, 0x1d, 0x42}
};
static const ULONG kTargetId = 0;
static const ULONG kSectorSize = 512;
static const SIZE_T kBackingSize = 1ull << 30;
static const ULONG kMaximumTransfer = 1u << 20;
static const ULONG kBatchSlots = 8;
static const ULONG kReadWorkers = 4;
static const ULONG kWriteWorkers = 4;
static const ULONG kWorkerCount = 8;
static const ULONG kWriteSlotCapacity =
    YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + kMaximumTransfer;
static const DWORD kHeartbeatIntervalMs = 2000;
static const DWORD kDefaultAckDelayMs = 4000;
static const ULONG kDefaultCycleIntervalSeconds = 20;
static const DWORD kOperationIdleTimeoutMs = 5000;
static const LONG kStatusInvalidParameter = (LONG)0xC000000DL;

enum class OperationState {
    ReadBatch,
    WriteBatch,
    EventSlot
};

struct Runtime;

struct Operation {
    OVERLAPPED Overlapped{};
    Runtime* Owner = nullptr;
    OperationState State = OperationState::ReadBatch;
    ULONG GroupId = 0;
    UINT32 PostedSlotCount = 0;
    /* Posted is true while the driver owns the IOCTL; Busy is true while a
       completion worker is processing the result and may re-post. The cycle
       path waits for both to fall before it removes the target. */
    std::atomic<bool> Posted{false};
    std::atomic<bool> Busy{false};
    std::vector<unsigned char> Request;
    std::vector<unsigned char> Output;
    std::vector<YUMEDISK_READ_BATCH_ACK> ReadPending;
    std::vector<YUMEDISK_WRITE_ACK_RANGE> WritePending;
};

struct Runtime {
    HANDLE Control = INVALID_HANDLE_VALUE;
    HANDLE CompletionPort = NULL;
    HANDLE StopEvent = NULL;
    UINT64 SessionId = 0;
    unsigned char* Backing = nullptr;
    std::atomic<UINT64> NextTxId{1};
    std::atomic<UINT64> ReadEvents{0};
    std::atomic<UINT64> ReadBytes{0};
    std::atomic<UINT64> WriteSlots{0};
    std::atomic<UINT64> WriteBytes{0};
    std::atomic<UINT64> AdoptAcks{0};
    std::atomic<UINT64> DelayedAcks{0};
    std::atomic<UINT64> Cycles{0};
    std::atomic<UINT64> Events{0};
    std::atomic<UINT64> Errors{0};
    std::atomic<bool> Paused{false};
    std::atomic<bool> FirstStopDelayPending{true};
    DWORD AckDelayMs = kDefaultAckDelayMs;
    std::vector<std::unique_ptr<Operation>> Operations;
    std::vector<HANDLE> Workers;
};

static Runtime* gRuntime = nullptr;

static void BuildMessage(
    std::vector<unsigned char>& buffer,
    ULONG command,
    UINT64 sessionId,
    UINT64 txId,
    ULONG targetId,
    ULONG payloadLength = 0)
{
    const size_t size = YUMEDISK_MESSAGE_BASE_SIZE + payloadLength;
    buffer.assign(size, 0);
    auto* message = reinterpret_cast<PYUMEDISK_MESSAGE>(buffer.data());
    message->Header.Size = static_cast<ULONG>(size);
    message->Header.Command = command;
    message->Header.SessionId = sessionId;
    message->Header.TxId = txId;
    message->Header.TargetId = targetId;
    message->Header.PayloadLength = payloadLength;
}

static bool ShouldStop(Runtime* runtime)
{
    return WaitForSingleObject(runtime->StopEvent, 0) == WAIT_OBJECT_0;
}

/* Paused covers the target remove/create window: workers stop posting new
   batches and leave their operations idle until the new instance is up. */
static bool ShouldPost(Runtime* runtime)
{
    return !ShouldStop(runtime) &&
        !runtime->Paused.load(std::memory_order_acquire);
}

static bool IsOperationIdle(const Operation* operation)
{
    return !operation->Posted.load(std::memory_order_acquire) &&
        !operation->Busy.load(std::memory_order_acquire);
}

static bool AllOperationsIdle(Runtime* runtime)
{
    for (const auto& operation : runtime->Operations) {
        if (!IsOperationIdle(operation.get())) {
            return false;
        }
    }
    return true;
}

static bool SendHeartbeat(Runtime* runtime);

static bool WaitAllOperationsIdle(Runtime* runtime, DWORD timeoutMs)
{
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    ULONGLONG nextHeartbeat = GetTickCount64() + kHeartbeatIntervalMs;
    while (!AllOperationsIdle(runtime)) {
        if (ShouldStop(runtime) || GetTickCount64() >= deadline) {
            return false;
        }
        if (GetTickCount64() >= nextHeartbeat) {
            /* The remove/create window can outlast the 10 second session
               watchdog, so keep the session alive while waiting. */
            if (!SendHeartbeat(runtime)) {
                return false;
            }
            nextHeartbeat = GetTickCount64() + kHeartbeatIntervalMs;
        }
        Sleep(10);
    }
    return true;
}

static void WaitBeforeLateAck(Runtime* runtime, DWORD delayMs)
{
    const ULONGLONG deadline = GetTickCount64() + delayMs;
    while (!ShouldStop(runtime)) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            break;
        }
        DWORD waitMs = static_cast<DWORD>(deadline - now);
        if (waitMs > 100) {
            waitMs = 100;
        }
        WaitForSingleObject(runtime->StopEvent, waitMs);
    }
}

static HANDLE OpenControlDevice()
{
    HDEVINFO infoSet = SetupDiGetClassDevsW(
        &kControlGuid,
        nullptr,
        nullptr,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (infoSet == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE control = INVALID_HANDLE_VALUE;
    DWORD lastError = ERROR_NOT_FOUND;
    for (DWORD index = 0;; ++index) {
        SP_DEVICE_INTERFACE_DATA interfaceData{};
        interfaceData.cbSize = sizeof(interfaceData);
        if (!SetupDiEnumDeviceInterfaces(
                infoSet,
                nullptr,
                &kControlGuid,
                index,
                &interfaceData)) {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                lastError = GetLastError();
            }
            break;
        }

        DWORD required = 0;
        SetupDiGetDeviceInterfaceDetailW(
            infoSet,
            &interfaceData,
            nullptr,
            0,
            &required,
            nullptr);
        if (required == 0) {
            lastError = GetLastError();
            continue;
        }

        std::vector<unsigned char> detailBuffer(required);
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detailBuffer.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(
                infoSet,
                &interfaceData,
                detail,
                required,
                nullptr,
                nullptr)) {
            lastError = GetLastError();
            continue;
        }

        control = CreateFileW(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (control != INVALID_HANDLE_VALUE) {
            break;
        }

        lastError = GetLastError();
    }

    SetupDiDestroyDeviceInfoList(infoSet);
    if (control == INVALID_HANDLE_VALUE) {
        SetLastError(lastError);
    }
    return control;
}

// The low event-handle bit keeps a synchronous management command out of the
// completion port that carries the batch and event completions.
static bool SendManagementCommand(
    HANDLE control,
    std::vector<unsigned char>& message,
    void* outputBuffer = nullptr,
    DWORD outputLength = 0,
    DWORD* transferredOut = nullptr)
{
    HANDLE eventHandle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (eventHandle == nullptr) {
        return false;
    }

    OVERLAPPED overlapped{};
    overlapped.hEvent = reinterpret_cast<HANDLE>(
        reinterpret_cast<ULONG_PTR>(eventHandle) | static_cast<ULONG_PTR>(1));
    DWORD transferred = 0;
    if (outputBuffer == nullptr) {
        outputBuffer = message.data();
        outputLength = static_cast<DWORD>(message.size());
    }

    BOOL ok = DeviceIoControl(
        control,
        IOCTL_YUMEDISK_APP_COMMAND,
        message.data(),
        static_cast<DWORD>(message.size()),
        outputBuffer,
        outputLength,
        &transferred,
        &overlapped);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        ok = GetOverlappedResult(control, &overlapped, &transferred, TRUE);
    }

    if (transferredOut != nullptr) {
        *transferredOut = transferred;
    }
    CloseHandle(eventHandle);
    return ok != FALSE;
}

static bool QuerySession(HANDLE control, UINT64* sessionId)
{
    /* QueryKmdfInfo takes no request payload but writes YUMEDISK_KMDF_INFO
       back through the same buffer, so the vector is sized for the response
       while Header.Size stays at the base message length. */
    const size_t responseSize = YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO);
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandQueryKmdfInfo,
        0,
        0,
        0,
        0);
    message.resize(responseSize, 0);
    DWORD transferred = 0;
    if (!SendManagementCommand(control, message, nullptr, 0, &transferred) ||
        transferred < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO)) {
        return false;
    }

    auto* response = reinterpret_cast<PYUMEDISK_MESSAGE>(message.data());
    if (response->Header.Status < 0 || response->Header.SessionId == 0) {
        SetLastError(ERROR_BAD_COMMAND);
        return false;
    }

    *sessionId = response->Header.SessionId;
    return true;
}

static bool SendHeartbeat(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(message, YumeDiskCommandHeartbeat, runtime->SessionId, 0, 0);
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

static bool CreateDisk(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandCreateDisk,
        runtime->SessionId,
        0,
        kTargetId,
        sizeof(YUMEDISK_CREATE_DISK));
    auto* request = reinterpret_cast<PYUMEDISK_CREATE_DISK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    request->TargetId = kTargetId;
    request->SectorSize = kSectorSize;
    request->ReadOnly = 0;
    request->ReadSplitBytes = kMaximumTransfer;
    request->SectorCount = kBackingSize / kSectorSize;
    request->DiskSizeBytes = kBackingSize;
    wcscpy_s(request->FriendlyName, L"Layer2 SlotProbe");
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

static bool RemoveDisk(Runtime* runtime)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandRemoveDisk,
        runtime->SessionId,
        0,
        kTargetId,
        sizeof(YUMEDISK_REMOVE_DISK));
    auto* request = reinterpret_cast<PYUMEDISK_REMOVE_DISK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    request->TargetId = kTargetId;
    request->Flags = 0;
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

static bool BeginIoctl(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    ZeroMemory(&operation->Overlapped, sizeof(operation->Overlapped));
    DWORD transferred = 0;
    BOOL ok = DeviceIoControl(
        runtime->Control,
        IOCTL_YUMEDISK_APP_COMMAND,
        operation->Request.data(),
        static_cast<DWORD>(operation->Request.size()),
        operation->Output.data(),
        static_cast<DWORD>(operation->Output.size()),
        &transferred,
        &operation->Overlapped);
    return ok != FALSE || GetLastError() == ERROR_IO_PENDING;
}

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

static bool PostReadBatch(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    if (!ShouldPost(runtime)) {
        return true;
    }

    const UINT32 ackCount = static_cast<UINT32>(operation->ReadPending.size());
    const ULONG payloadLength = static_cast<ULONG>(YUMEDISK_READ_BATCH_SIZE(ackCount));
    BuildMessage(
        operation->Request,
        YumeDiskCommandReadBatch,
        runtime->SessionId,
        runtime->NextTxId.fetch_add(1, std::memory_order_relaxed),
        kTargetId,
        payloadLength);

    auto* batch = reinterpret_cast<PYUMEDISK_READ_BATCH>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->Request.data())->Payload);
    batch->KernelVa = 0;
    batch->Capacity = 0;
    batch->AckCount = ackCount;
    batch->SlotCount = kBatchSlots;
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
    operation->PostedSlotCount = kBatchSlots;

    operation->Posted.store(true, std::memory_order_release);
    if (!BeginIoctl(operation)) {
        operation->Posted.store(false, std::memory_order_release);
        return false;
    }

    operation->ReadPending.clear();
    return true;
}

static bool PostWriteBatch(Operation* operation)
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

static bool PostEventSlot(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    if (!ShouldPost(runtime)) {
        return true;
    }

    BuildMessage(
        operation->Request,
        YumeDiskCommandPostEventSlot,
        runtime->SessionId,
        runtime->NextTxId.fetch_add(1, std::memory_order_relaxed),
        kTargetId,
        0);
    ZeroMemory(operation->Output.data(), operation->Output.size());
    operation->Posted.store(true, std::memory_order_release);
    if (!BeginIoctl(operation)) {
        operation->Posted.store(false, std::memory_order_release);
        return false;
    }

    return true;
}

static bool IsReadEventValid(
    const YUMEDISK_READ_SLOT_EVENT& eventRecord,
    UINT64* outOffset)
{
    if (eventRecord.EventId == 0 ||
        eventRecord.TargetId != kTargetId ||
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

static bool HandleReadBatchCompletion(Operation* operation)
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

static bool HandleWriteBatchCompletion(Operation* operation)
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

static bool SendAdoptStagingAck(Runtime* runtime, UINT32 attempt)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandAdoptStagingAck,
        runtime->SessionId,
        0,
        kTargetId,
        sizeof(YUMEDISK_ADOPT_STAGING_ACK));
    auto* ack = reinterpret_cast<PYUMEDISK_ADOPT_STAGING_ACK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Payload);
    ack->Status = 0;
    ack->AdoptedCount = 0;
    ack->RemainingCount = 0;
    /* 回显 StopPending 的 attempt：驱动只接受当前等待编号的 ack。 */
    ack->Reserved = attempt;
    if (!SendManagementCommand(runtime->Control, message)) {
        return false;
    }
    return reinterpret_cast<PYUMEDISK_MESSAGE>(message.data())->Header.Status >= 0;
}

static bool HandleEventSlotCompletion(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    auto* eventRecord = reinterpret_cast<const YUMEDISK_DISK_EVENT*>(
        operation->Output.data());
    runtime->Events.fetch_add(1, std::memory_order_relaxed);

    switch (eventRecord->EventKind) {
    case YumeDiskDiskEventStopPending:
    {
        const UINT32 attempt = eventRecord->Flags;
        const bool delayed =
            runtime->AckDelayMs != 0 &&
            runtime->FirstStopDelayPending.exchange(false);
        wprintf(
            L"event=StopPending target=%lu attempt=%lu status=0x%08lX delayed=%lu\n",
            static_cast<unsigned long>(kTargetId),
            static_cast<unsigned long>(attempt),
            static_cast<unsigned long>(eventRecord->Status),
            delayed ? 1ul : 0ul);

        if (delayed) {
            /* The driver waits 3 seconds for the ack. Sleeping past that
               window makes the driver discard the event and reject the late
               ack; the next START STOP UNIT takes a new attempt and is
               answered immediately. */
            wprintf(
                L"delayed_ack begin target=%lu attempt=%lu delay_ms=%lu "
                L"expected_driver_timeout_ms=3000\n",
                static_cast<unsigned long>(kTargetId),
                static_cast<unsigned long>(attempt),
                static_cast<unsigned long>(runtime->AckDelayMs));
            WaitBeforeLateAck(runtime, runtime->AckDelayMs);
        }

        if (SendAdoptStagingAck(runtime, attempt)) {
            runtime->AdoptAcks.fetch_add(1, std::memory_order_relaxed);
            if (delayed) {
                runtime->DelayedAcks.fetch_add(1, std::memory_order_relaxed);
            }
            wprintf(
                L"adopt_ack target=%lu attempt=%lu delayed=%lu sent=ok\n",
                static_cast<unsigned long>(kTargetId),
                static_cast<unsigned long>(attempt),
                delayed ? 1ul : 0ul);
        } else {
            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            wprintf(
                L"adopt_ack target=%lu attempt=%lu delayed=%lu sent=failed error=%lu\n",
                static_cast<unsigned long>(kTargetId),
                static_cast<unsigned long>(attempt),
                delayed ? 1ul : 0ul,
                static_cast<unsigned long>(GetLastError()));
        }
        return PostEventSlot(operation);
    }

    case YumeDiskDiskEventTargetRemoved:
        wprintf(L"event=TargetRemoved target=%lu\n", static_cast<unsigned long>(kTargetId));
        fflush(stdout);
        SetEvent(runtime->StopEvent);
        return true;

    case YumeDiskDiskEventReserved0:
    default:
        wprintf(
            L"event=unknown kind=%lu\n",
            static_cast<unsigned long>(eventRecord->EventKind));
        return PostEventSlot(operation);
    }
}

static bool ResumeOperation(Operation* operation)
{
    switch (operation->State) {
    case OperationState::ReadBatch:
        return PostReadBatch(operation);
    case OperationState::WriteBatch:
        return PostWriteBatch(operation);
    case OperationState::EventSlot:
        return PostEventSlot(operation);
    }

    return false;
}

/* Remove and re-create the same target. The new CreateDisk increments the
   driver's target instance and resets the event latch; the probe proves the
   reset by draining every old operation, creating again, and re-posting the
   event slot on the new instance. A stale latch would complete the fresh slot
   with an old event instead of leaving it pending. */
static bool RunCreateRemoveCycle(Runtime* runtime, UINT32 cycleIndex)
{
    wprintf(
        L"cycle=%lu target=%lu remove=begin\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kTargetId));
    fflush(stdout);
    runtime->Paused.store(true, std::memory_order_release);

    if (!RemoveDisk(runtime)) {
        wprintf(
            L"cycle=%lu target=%lu remove=failed error=%lu\n",
            static_cast<unsigned long>(cycleIndex),
            static_cast<unsigned long>(kTargetId),
            static_cast<unsigned long>(GetLastError()));
        runtime->Paused.store(false, std::memory_order_release);
        return false;
    }

    DWORD idleTimeoutMs = kOperationIdleTimeoutMs;
    if (runtime->AckDelayMs + 2000 > idleTimeoutMs) {
        idleTimeoutMs = runtime->AckDelayMs + 2000;
    }
    if (!WaitAllOperationsIdle(runtime, idleTimeoutMs)) {
        /* Any IOCTL the remove path did not settle is cancelled so the new
           instance never inherits an operation that still owns its OVERLAPPED. */
        CancelIoEx(runtime->Control, nullptr);
        if (!WaitAllOperationsIdle(runtime, idleTimeoutMs)) {
            wprintf(
                L"cycle=%lu target=%lu operations_idle=timeout\n",
                static_cast<unsigned long>(cycleIndex),
                static_cast<unsigned long>(kTargetId));
            return false;
        }
    }
    wprintf(
        L"cycle=%lu target=%lu remove=ok operations_idle=ok\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kTargetId));

    if (!CreateDisk(runtime)) {
        wprintf(
            L"cycle=%lu target=%lu create=failed error=%lu\n",
            static_cast<unsigned long>(cycleIndex),
            static_cast<unsigned long>(kTargetId),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }

    /* Acks built against the removed instance no longer refer to a live event.
       Drop them and start the new instance with empty batches. */
    for (const auto& operation : runtime->Operations) {
        operation->ReadPending.clear();
        operation->WritePending.clear();
    }

    runtime->Paused.store(false, std::memory_order_release);
    const UINT64 eventsBefore = runtime->Events.load(std::memory_order_relaxed);
    for (const auto& operation : runtime->Operations) {
        if (!ResumeOperation(operation.get())) {
            wprintf(
                L"cycle=%lu target=%lu repost=failed error=%lu\n",
                static_cast<unsigned long>(cycleIndex),
                static_cast<unsigned long>(kTargetId),
                static_cast<unsigned long>(GetLastError()));
            return false;
        }
    }

    /* A stale latch or an old-instance event would complete the fresh event
       slot right away. Leave the new instance quiet for a short window and
       check that no event arrived on its own. */
    Sleep(250);
    const UINT64 eventsAfter = runtime->Events.load(std::memory_order_relaxed);
    const bool latchClean =
        eventsAfter == eventsBefore && !ShouldStop(runtime);

    runtime->Cycles.store(cycleIndex, std::memory_order_relaxed);
    wprintf(
        L"cycle=%lu target=%lu create=ok instance_reset=behavioral "
        L"latch_reset=%s repost=ok\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kTargetId),
        latchClean ? L"verified" : L"unexpected_event");
    fflush(stdout);
    return latchClean;
}

static DWORD WINAPI CompletionWorker(void* context)
{
    auto* runtime = static_cast<Runtime*>(context);
    for (;;) {
        DWORD transferred = 0;
        ULONG_PTR completionKey = 0;
        OVERLAPPED* overlapped = nullptr;
        BOOL ok = GetQueuedCompletionStatus(
            runtime->CompletionPort,
            &transferred,
            &completionKey,
            &overlapped,
            INFINITE);
        if (overlapped == nullptr) {
            break;
        }

        auto* operation = reinterpret_cast<Operation*>(
            reinterpret_cast<unsigned char*>(overlapped) - offsetof(Operation, Overlapped));
        operation->Posted.store(false, std::memory_order_release);
        if (!ok) {
            if (ShouldStop(runtime) ||
                runtime->Paused.load(std::memory_order_acquire)) {
                continue;
            }

            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            Sleep(10);
            if (!ResumeOperation(operation)) {
                runtime->Errors.fetch_add(1, std::memory_order_relaxed);
                SetEvent(runtime->StopEvent);
            }
            continue;
        }

        operation->Busy.store(true, std::memory_order_release);
        bool started = false;
        switch (operation->State) {
        case OperationState::ReadBatch:
            started = HandleReadBatchCompletion(operation);
            break;
        case OperationState::WriteBatch:
            started = HandleWriteBatchCompletion(operation);
            break;
        case OperationState::EventSlot:
            started = HandleEventSlotCompletion(operation);
            break;
        }
        operation->Busy.store(false, std::memory_order_release);

        if (!started && !ShouldStop(runtime)) {
            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            SetEvent(runtime->StopEvent);
        }
    }
    return 0;
}

static BOOL WINAPI ConsoleHandler(DWORD controlType)
{
    if ((controlType == CTRL_C_EVENT || controlType == CTRL_BREAK_EVENT ||
         controlType == CTRL_CLOSE_EVENT) && gRuntime != nullptr) {
        SetEvent(gRuntime->StopEvent);
        return TRUE;
    }
    return FALSE;
}

static void PrintCounters(const Runtime& runtime)
{
    wprintf(
        L"read_events=%llu read_bytes=%llu write_slots=%llu write_bytes=%llu "
        L"adopt_acks=%llu delayed_acks=%llu cycles=%llu errors=%llu\n",
        static_cast<unsigned long long>(runtime.ReadEvents.load()),
        static_cast<unsigned long long>(runtime.ReadBytes.load()),
        static_cast<unsigned long long>(runtime.WriteSlots.load()),
        static_cast<unsigned long long>(runtime.WriteBytes.load()),
        static_cast<unsigned long long>(runtime.AdoptAcks.load()),
        static_cast<unsigned long long>(runtime.DelayedAcks.load()),
        static_cast<unsigned long long>(runtime.Cycles.load()),
        static_cast<unsigned long long>(runtime.Errors.load()));
    fflush(stdout);
}

// Sends the acks a write worker built but could not post, one standalone
// write-commit batch per worker. Only the shutdown path uses the standalone
// command; the steady state carries these acks on the next write batch.
static void FlushWriteCommit(Runtime* runtime)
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

static void Cleanup(Runtime* runtime)
{
    if (runtime->StopEvent != nullptr) {
        SetEvent(runtime->StopEvent);
    }
    if (runtime->Control != INVALID_HANDLE_VALUE) {
        CancelIoEx(runtime->Control, nullptr);
    }
    if (runtime->CompletionPort != nullptr) {
        for (size_t index = 0; index < runtime->Workers.size(); ++index) {
            PostQueuedCompletionStatus(runtime->CompletionPort, 0, 0, nullptr);
        }
    }
    if (!runtime->Workers.empty()) {
        WaitForMultipleObjects(
            static_cast<DWORD>(runtime->Workers.size()),
            runtime->Workers.data(),
            TRUE,
            10000);
        for (HANDLE worker : runtime->Workers) {
            CloseHandle(worker);
        }
        runtime->Workers.clear();
    }
    if (runtime->Control != INVALID_HANDLE_VALUE) {
        FlushWriteCommit(runtime);
        RemoveDisk(runtime);
        CloseHandle(runtime->Control);
        runtime->Control = INVALID_HANDLE_VALUE;
    }
    if (runtime->CompletionPort != nullptr) {
        CloseHandle(runtime->CompletionPort);
        runtime->CompletionPort = nullptr;
    }
    if (runtime->Backing != nullptr) {
        VirtualFree(runtime->Backing, 0, MEM_RELEASE);
        runtime->Backing = nullptr;
    }
    if (runtime->StopEvent != nullptr) {
        CloseHandle(runtime->StopEvent);
        runtime->StopEvent = nullptr;
    }
}

static std::unique_ptr<Operation> CreateOperation(
    Runtime* runtime,
    OperationState state,
    ULONG groupId,
    SIZE_T outputSize)
{
    auto operation = std::make_unique<Operation>();
    operation->Owner = runtime;
    operation->State = state;
    operation->GroupId = groupId;
    operation->Output.resize(outputSize);
    return operation;
}

int wmain(int argc, wchar_t** argv)
{
    unsigned int durationSeconds = 900;
    unsigned int cycles = 0;
    unsigned int ackDelayMs = kDefaultAckDelayMs;
    unsigned int cycleIntervalSeconds = kDefaultCycleIntervalSeconds;
    if (argc > 1) {
        durationSeconds = _wtoi(argv[1]);
        if (durationSeconds == 0) {
            fwprintf(
                stderr,
                L"usage: Layer2SlotProbe.exe [duration-seconds] [cycles] "
                L"[ack-delay-ms] [cycle-interval-seconds]\n");
            return 1;
        }
    }
    if (argc > 2) {
        cycles = _wtoi(argv[2]);
    }
    if (argc > 3) {
        ackDelayMs = _wtoi(argv[3]);
    }
    if (argc > 4) {
        cycleIntervalSeconds = _wtoi(argv[4]);
    }
    if (ackDelayMs > 60000 || (cycles != 0 && cycleIntervalSeconds == 0)) {
        fwprintf(
            stderr,
            L"usage: Layer2SlotProbe.exe [duration-seconds] [cycles] "
            L"[ack-delay-ms] [cycle-interval-seconds]\n");
        return 1;
    }

    Runtime runtime;
    runtime.AckDelayMs = static_cast<DWORD>(ackDelayMs);
    runtime.StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    runtime.Control = OpenControlDevice();
    if (runtime.StopEvent == nullptr || runtime.Control == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"open control failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 2;
    }

    if (!QuerySession(runtime.Control, &runtime.SessionId)) {
        fwprintf(stderr, L"query session failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 3;
    }
    wprintf(L"session=%llu\n", static_cast<unsigned long long>(runtime.SessionId));

    runtime.Backing = static_cast<unsigned char*>(VirtualAlloc(
        nullptr,
        kBackingSize,
        MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE));
    if (runtime.Backing == nullptr) {
        fwprintf(stderr, L"allocate 1 GiB backing failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 4;
    }
    for (SIZE_T offset = 0; offset < kBackingSize; offset += 4096) {
        *reinterpret_cast<volatile ULONG*>(runtime.Backing + offset) = 0;
    }
    wprintf(L"backing=1 GiB regular committed memory, pages pre-faulted\n");

    if (!SendHeartbeat(&runtime) || !CreateDisk(&runtime)) {
        fwprintf(stderr, L"create disk failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 5;
    }
    wprintf(L"target=0 size=1 GiB sector=512 read_split=1 MiB name=Layer2 SlotProbe\n");

    runtime.CompletionPort = CreateIoCompletionPort(
        runtime.Control,
        nullptr,
        0,
        kWorkerCount);
    if (runtime.CompletionPort == nullptr) {
        fwprintf(stderr, L"create completion port failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 6;
    }

    const SIZE_T readOutputSize =
        YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        static_cast<SIZE_T>(kBatchSlots) * sizeof(YUMEDISK_READ_SLOT_EVENT) +
        static_cast<SIZE_T>(kBatchSlots) * kMaximumTransfer;
    const SIZE_T writeOutputSize =
        YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
        static_cast<SIZE_T>(kBatchSlots) * kWriteSlotCapacity;

    runtime.Operations.reserve(kReadWorkers + kWriteWorkers + 1);
    for (ULONG index = 0; index < kReadWorkers; ++index) {
        auto operation = CreateOperation(
            &runtime,
            OperationState::ReadBatch,
            index + 1,
            readOutputSize);
        if (!PostReadBatch(operation.get())) {
            fwprintf(stderr, L"post initial read batch failed: %lu\n", GetLastError());
            Cleanup(&runtime);
            return 7;
        }
        runtime.Operations.push_back(std::move(operation));
    }
    for (ULONG index = 0; index < kWriteWorkers; ++index) {
        auto operation = CreateOperation(
            &runtime,
            OperationState::WriteBatch,
            index + 1,
            writeOutputSize);
        if (!PostWriteBatch(operation.get())) {
            fwprintf(stderr, L"post initial write batch failed: %lu\n", GetLastError());
            Cleanup(&runtime);
            return 8;
        }
        runtime.Operations.push_back(std::move(operation));
    }
    auto eventOperation = CreateOperation(
        &runtime,
        OperationState::EventSlot,
        0,
        sizeof(YUMEDISK_DISK_EVENT));
    if (!PostEventSlot(eventOperation.get())) {
        fwprintf(stderr, L"post event slot failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 9;
    }
    runtime.Operations.push_back(std::move(eventOperation));

    for (ULONG index = 0; index < kWorkerCount; ++index) {
        HANDLE worker = CreateThread(nullptr, 0, CompletionWorker, &runtime, 0, nullptr);
        if (worker == nullptr) {
            fwprintf(stderr, L"create worker failed: %lu\n", GetLastError());
            Cleanup(&runtime);
            return 10;
        }
        runtime.Workers.push_back(worker);
    }

    gRuntime = &runtime;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    wprintf(
        L"ready read_workers=%lu write_workers=%lu batch_slots=%lu workers=%lu "
        L"duration=%u seconds cycles=%u ack_delay_ms=%u cycle_interval=%u seconds\n",
        static_cast<unsigned long>(kReadWorkers),
        static_cast<unsigned long>(kWriteWorkers),
        static_cast<unsigned long>(kBatchSlots),
        static_cast<unsigned long>(kWorkerCount),
        durationSeconds,
        cycles,
        ackDelayMs,
        cycleIntervalSeconds);
    fflush(stdout);

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationSeconds) * 1000;
    const ULONGLONG cycleIntervalMs =
        static_cast<ULONGLONG>(cycleIntervalSeconds) * 1000;
    ULONGLONG nextCycle = GetTickCount64() + cycleIntervalMs;
    UINT32 cyclesDone = 0;
    while (WaitForSingleObject(runtime.StopEvent, kHeartbeatIntervalMs) == WAIT_TIMEOUT) {
        if (!SendHeartbeat(&runtime)) {
            fwprintf(stderr, L"heartbeat failed: %lu\n", GetLastError());
            runtime.Errors.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        PrintCounters(runtime);
        if (GetTickCount64() >= deadline) {
            break;
        }
        if (cyclesDone < cycles && GetTickCount64() >= nextCycle) {
            if (!RunCreateRemoveCycle(&runtime, cyclesDone + 1)) {
                runtime.Errors.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            cyclesDone++;
            nextCycle = GetTickCount64() + cycleIntervalMs;
        }
    }

    PrintCounters(runtime);
    const UINT64 errors = runtime.Errors.load();
    SetConsoleCtrlHandler(ConsoleHandler, FALSE);
    gRuntime = nullptr;
    Cleanup(&runtime);
    return errors == 0 ? 0 : 11;
}
