#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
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
static const ULONG kReadSlotCount = 64;
static const ULONG kWriteSlotCount = 64;
static const ULONG kWorkerCount = 8;
static const DWORD kHeartbeatIntervalMs = 2000;

enum class OperationState {
    ReadSlot,
    WriteSlot,
    ReadAck,
    WriteAck
};

struct Runtime;

struct Operation {
    OVERLAPPED Overlapped{};
    Runtime* Owner = nullptr;
    OperationState State = OperationState::ReadSlot;
    UINT64 SlotId = 0;
    std::vector<unsigned char> SlotRequest;
    std::vector<unsigned char> SlotOutput;
    std::vector<unsigned char> AckRequest;
    std::vector<unsigned char> AckOutput;
};

struct Runtime {
    HANDLE Control = INVALID_HANDLE_VALUE;
    HANDLE CompletionPort = NULL;
    HANDLE StopEvent = NULL;
    UINT64 SessionId = 0;
    unsigned char* Backing = nullptr;
    std::atomic<UINT64> NextSlotId{1};
    std::atomic<UINT64> ReadCompletions{0};
    std::atomic<UINT64> WriteCompletions{0};
    std::atomic<UINT64> AckCompletions{0};
    std::atomic<UINT64> Errors{0};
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
    ULONG payloadLength = 0,
    ULONG payloadCapacity = 0)
{
    if (payloadCapacity < payloadLength) {
        payloadCapacity = payloadLength;
    }

    const size_t size = YUMEDISK_MESSAGE_BASE_SIZE + payloadCapacity;
    buffer.assign(size, 0);
    auto* message = reinterpret_cast<PYUMEDISK_MESSAGE>(buffer.data());
    message->Header.Size = static_cast<ULONG>(size);
    message->Header.Command = command;
    message->Header.SessionId = sessionId;
    message->Header.TxId = txId;
    message->Header.TargetId = targetId;
    message->Header.PayloadLength = payloadLength;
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

// The low event-handle bit prevents synchronous management commands from
// adding packets to the slot completion port.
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
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandQueryKmdfInfo,
        0,
        0,
        0,
        0,
        sizeof(YUMEDISK_KMDF_INFO));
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

static bool QueryDebugState(Runtime* runtime, YUMEDISK_DEBUG_STATE* debugState)
{
    std::vector<unsigned char> message;
    BuildMessage(
        message,
        YumeDiskCommandQueryDebugState,
        runtime->SessionId,
        0,
        kTargetId,
        0,
        sizeof(YUMEDISK_DEBUG_STATE));
    DWORD transferred = 0;
    if (!SendManagementCommand(runtime->Control, message, nullptr, 0, &transferred) ||
        transferred < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_DEBUG_STATE)) {
        return false;
    }

    auto* response = reinterpret_cast<PYUMEDISK_MESSAGE>(message.data());
    if (response->Header.Status < 0) {
        return false;
    }
    *debugState = *reinterpret_cast<PYUMEDISK_DEBUG_STATE>(response->Payload);
    return true;
}

static bool BeginIoctl(
    Runtime* runtime,
    Operation* operation,
    std::vector<unsigned char>& input,
    std::vector<unsigned char>& output)
{
    ZeroMemory(&operation->Overlapped, sizeof(operation->Overlapped));
    DWORD transferred = 0;
    BOOL ok = DeviceIoControl(
        runtime->Control,
        IOCTL_YUMEDISK_APP_COMMAND,
        input.data(),
        static_cast<DWORD>(input.size()),
        output.data(),
        static_cast<DWORD>(output.size()),
        &transferred,
        &operation->Overlapped);
    return ok != FALSE || GetLastError() == ERROR_IO_PENDING;
}

static bool PostSlot(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    const bool write = operation->State == OperationState::WriteSlot ||
                       operation->State == OperationState::WriteAck;
    operation->State = write ? OperationState::WriteSlot : OperationState::ReadSlot;
    operation->SlotId = runtime->NextSlotId.fetch_add(1, std::memory_order_relaxed);
    BuildMessage(
        operation->SlotRequest,
        write ? YumeDiskCommandPostWriteSlot : YumeDiskCommandPostReadSlot,
        runtime->SessionId,
        operation->SlotId,
        kTargetId);
    ZeroMemory(operation->SlotOutput.data(), operation->SlotOutput.size());
    return BeginIoctl(runtime, operation, operation->SlotRequest, operation->SlotOutput);
}

static bool BeginReadAck(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    auto* eventRecord = reinterpret_cast<const YUMEDISK_READ_SLOT_EVENT*>(
        operation->SlotOutput.data());
    const UINT64 byteOffset = eventRecord->Lba * kSectorSize;
    if (eventRecord->EventId == 0 ||
        eventRecord->TargetId != kTargetId ||
        eventRecord->DataLength > kMaximumTransfer ||
        byteOffset > kBackingSize ||
        eventRecord->DataLength > kBackingSize - byteOffset) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }

    operation->AckOutput.resize(eventRecord->DataLength == 0 ? 1 : eventRecord->DataLength);
    if (eventRecord->DataLength != 0) {
        memcpy(
            operation->AckOutput.data(),
            runtime->Backing + byteOffset,
            eventRecord->DataLength);
    }
    BuildMessage(
        operation->AckRequest,
        YumeDiskCommandReadAck,
        runtime->SessionId,
        0,
        kTargetId,
        sizeof(YUMEDISK_READ_ACK));
    auto* ack = reinterpret_cast<PYUMEDISK_READ_ACK>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->AckRequest.data())->Payload);
    ack->EventId = eventRecord->EventId;
    ack->IoStatus = 0;
    ack->DataLength = eventRecord->DataLength;
    ack->KernelVa = 0;
    operation->State = OperationState::ReadAck;
    return BeginIoctl(runtime, operation, operation->AckRequest, operation->AckOutput);
}

static bool BeginWriteAck(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    auto* header = reinterpret_cast<const YUMEDISK_WRITE_SLOT_HEADER*>(
        operation->SlotOutput.data());
    const UINT64 byteOffset = header->Lba * kSectorSize;
    if (header->EventId == 0 ||
        header->TargetId != kTargetId ||
        header->DataLength > kMaximumTransfer ||
        header->DataLength > operation->SlotOutput.size() - YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE ||
        byteOffset > kBackingSize ||
        header->DataLength > kBackingSize - byteOffset) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }

    memcpy(runtime->Backing + byteOffset, header->Data, header->DataLength);
    const ULONG payloadLength = YUMEDISK_WRITE_ACK_BATCH_SIZE(1);
    BuildMessage(
        operation->AckRequest,
        YumeDiskCommandWriteAckBatch,
        runtime->SessionId,
        0,
        kTargetId,
        payloadLength);
    auto* batch = reinterpret_cast<PYUMEDISK_WRITE_ACK_BATCH>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->AckRequest.data())->Payload);
    batch->RangeCount = 1;
    batch->Ranges[0].EventId = header->EventId;
    batch->Ranges[0].SeqBase = header->Seq;
    batch->Ranges[0].SeqCount = 1;
    batch->Ranges[0].IoStatus = 0;
    operation->AckOutput.resize(operation->AckRequest.size());
    operation->State = OperationState::WriteAck;
    return BeginIoctl(runtime, operation, operation->AckRequest, operation->AckOutput);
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
        if (!ok) {
            if (WaitForSingleObject(runtime->StopEvent, 0) != WAIT_OBJECT_0) {
                runtime->Errors.fetch_add(1, std::memory_order_relaxed);
                if (!PostSlot(operation)) {
                    runtime->Errors.fetch_add(1, std::memory_order_relaxed);
                }
            }
            continue;
        }

        bool started = false;
        switch (operation->State) {
        case OperationState::ReadSlot:
            runtime->ReadCompletions.fetch_add(1, std::memory_order_relaxed);
            started = BeginReadAck(operation);
            break;
        case OperationState::WriteSlot:
            runtime->WriteCompletions.fetch_add(1, std::memory_order_relaxed);
            started = BeginWriteAck(operation);
            break;
        case OperationState::ReadAck:
        case OperationState::WriteAck:
            runtime->AckCompletions.fetch_add(1, std::memory_order_relaxed);
            started = PostSlot(operation);
            break;
        }

        if (!started && WaitForSingleObject(runtime->StopEvent, 0) != WAIT_OBJECT_0) {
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
        L"read_slots=%llu write_slots=%llu acks=%llu errors=%llu\n",
        static_cast<unsigned long long>(runtime.ReadCompletions.load()),
        static_cast<unsigned long long>(runtime.WriteCompletions.load()),
        static_cast<unsigned long long>(runtime.AckCompletions.load()),
        static_cast<unsigned long long>(runtime.Errors.load()));
    fflush(stdout);
}

static void PrintDebugState(const YUMEDISK_DEBUG_STATE& state)
{
    wprintf(
        L"driver read_queued=%llu read_issued=%llu read_acked=%llu read_done=%llu "
        L"write_queued=%llu write_issued=%llu write_acked=%llu write_done=%llu\n",
        static_cast<unsigned long long>(state.ReadRequestsQueued),
        static_cast<unsigned long long>(state.ReadSlotsIssued),
        static_cast<unsigned long long>(state.ReadAcksApplied),
        static_cast<unsigned long long>(state.ReadRequestsCompleted),
        static_cast<unsigned long long>(state.WriteRequestsQueued),
        static_cast<unsigned long long>(state.WriteFragmentsIssued),
        static_cast<unsigned long long>(state.WriteAcksApplied),
        static_cast<unsigned long long>(state.WriteRequestsCompleted));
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

int wmain(int argc, wchar_t** argv)
{
    unsigned int durationSeconds = 900;
    if (argc > 1) {
        durationSeconds = _wtoi(argv[1]);
        if (durationSeconds == 0) {
            fwprintf(stderr, L"usage: Layer2SlotProbe.exe [duration-seconds]\n");
            return 1;
        }
    }

    Runtime runtime;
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

    for (ULONG index = 0; index < kWorkerCount; ++index) {
        HANDLE worker = CreateThread(nullptr, 0, CompletionWorker, &runtime, 0, nullptr);
        if (worker == nullptr) {
            fwprintf(stderr, L"create worker failed: %lu\n", GetLastError());
            Cleanup(&runtime);
            return 7;
        }
        runtime.Workers.push_back(worker);
    }

    runtime.Operations.reserve(kReadSlotCount + kWriteSlotCount);
    for (ULONG index = 0; index < kReadSlotCount + kWriteSlotCount; ++index) {
        auto operation = std::make_unique<Operation>();
        operation->Owner = &runtime;
        operation->State = index < kReadSlotCount
            ? OperationState::ReadSlot
            : OperationState::WriteSlot;
        operation->SlotOutput.resize(index < kReadSlotCount
            ? sizeof(YUMEDISK_READ_SLOT_EVENT)
            : YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + kMaximumTransfer);
        if (!PostSlot(operation.get())) {
            fwprintf(stderr, L"post initial slot failed: %lu\n", GetLastError());
            Cleanup(&runtime);
            return 8;
        }
        runtime.Operations.push_back(std::move(operation));
    }

    gRuntime = &runtime;
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);
    wprintf(
        L"ready read_slots=%lu write_slots=%lu workers=%lu duration=%u seconds\n",
        kReadSlotCount,
        kWriteSlotCount,
        kWorkerCount,
        durationSeconds);
    fflush(stdout);

    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(durationSeconds) * 1000;
    while (WaitForSingleObject(runtime.StopEvent, kHeartbeatIntervalMs) == WAIT_TIMEOUT) {
        if (!SendHeartbeat(&runtime)) {
            fwprintf(stderr, L"heartbeat failed: %lu\n", GetLastError());
            runtime.Errors.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (GetTickCount64() >= deadline) {
            break;
        }
    }

    YUMEDISK_DEBUG_STATE debugState{};
    if (QueryDebugState(&runtime, &debugState)) {
        PrintDebugState(debugState);
    }
    PrintCounters(runtime);
    const UINT64 errors = runtime.Errors.load();
    SetConsoleCtrlHandler(ConsoleHandler, FALSE);
    gRuntime = nullptr;
    Cleanup(&runtime);
    return errors == 0 ? 0 : 9;
}
