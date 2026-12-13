#include "probe.h"

void BuildMessage(
    std::vector<unsigned char>& buffer,
    ULONG command,
    UINT64 sessionId,
    UINT64 txId,
    ULONG diskHandle,
    ULONG payloadLength)
{
    const size_t size = YUMEDISK_MESSAGE_BASE_SIZE + payloadLength;
    buffer.assign(size, 0);
    auto* message = reinterpret_cast<PYUMEDISK_MESSAGE>(buffer.data());
    message->Header.Size = static_cast<ULONG>(size);
    message->Header.Command = command;
    message->Header.SessionId = sessionId;
    message->Header.TxId = txId;
    message->Header.DiskHandle = diskHandle;
    message->Header.PayloadLength = payloadLength;
}

bool ShouldStop(Runtime* runtime)
{
    return WaitForSingleObject(runtime->StopEvent, 0) == WAIT_OBJECT_0;
}

/* Paused covers the disk remove/create window: workers stop posting new
   batches and leave their operations idle until the new instance is up. */
bool ShouldPost(Runtime* runtime)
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
        /* The session event slot stays pending across a disk cycle; it does
           not belong to the removed disk instance. */
        if (operation->State == OperationState::EventSlot) {
            continue;
        }
        if (!IsOperationIdle(operation.get())) {
            return false;
        }
    }
    return true;
}

bool WaitAllOperationsIdle(Runtime* runtime, DWORD timeoutMs)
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

void WaitBeforeLateAck(Runtime* runtime, DWORD delayMs)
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

/* Slot path owns a private committed buffer. Page path owns a pagefile-backed
   section and hands its handle to CreateDisk; the miniport maps the same pages
   and serves system I/O without a userspace round trip. */
bool InitializeMedia(Runtime* runtime)
{
    if (runtime->Path == ProbePath::Page) {
        HANDLE section = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            static_cast<DWORD>(static_cast<ULONGLONG>(kBackingSize) >> 32),
            static_cast<DWORD>(static_cast<ULONGLONG>(kBackingSize) & 0xFFFFFFFFull),
            nullptr);
        if (section == nullptr) {
            return false;
        }

        void* view = MapViewOfFile(
            section,
            FILE_MAP_READ | FILE_MAP_WRITE,
            0,
            0,
            kBackingSize);
        if (view == nullptr) {
            CloseHandle(section);
            return false;
        }

        runtime->MediaSection = section;
        runtime->Backing = static_cast<unsigned char*>(view);
    } else {
        runtime->Backing = static_cast<unsigned char*>(VirtualAlloc(
            nullptr,
            kBackingSize,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE));
        if (runtime->Backing == nullptr) {
            return false;
        }
    }

    for (SIZE_T offset = 0; offset < kBackingSize; offset += 4096) {
        *reinterpret_cast<volatile ULONG*>(runtime->Backing + offset) = 0;
    }
    return true;
}

void ReleaseMedia(Runtime* runtime)
{
    if (runtime->Backing != nullptr) {
        if (runtime->Path == ProbePath::Page) {
            UnmapViewOfFile(runtime->Backing);
        } else {
            VirtualFree(runtime->Backing, 0, MEM_RELEASE);
        }
        runtime->Backing = nullptr;
    }
    if (runtime->MediaSection != nullptr) {
        CloseHandle(runtime->MediaSection);
        runtime->MediaSection = nullptr;
    }
}

bool BeginIoctl(Operation* operation)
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

std::unique_ptr<Operation> CreateOperation(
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
