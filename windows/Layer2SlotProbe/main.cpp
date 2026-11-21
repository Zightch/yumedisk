#include "probe/probe.h"

#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "setupapi.lib")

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
