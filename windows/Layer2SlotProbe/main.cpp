#include "probe/probe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "setupapi.lib")

static void PrintUsage()
{
    fwprintf(
        stderr,
        L"usage: Layer2SlotProbe.exe [slot|page|path=slot|path=page] "
        L"[duration-seconds] [cycles] [ack-delay-ms] [cycle-interval-seconds]\n"
        L"  default path=slot, duration=900, cycles=0, ack-delay=4000, "
        L"cycle-interval=20\n");
}

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* pathText = L"slot";
    int argIndex = 1;
    if (argc > 1) {
        if (wcscmp(argv[1], L"slot") == 0 || wcscmp(argv[1], L"page") == 0) {
            pathText = argv[1];
            argIndex = 2;
        } else if (wcsncmp(argv[1], L"path=", 5) == 0) {
            pathText = argv[1] + 5;
            argIndex = 2;
        }
    }

    ProbePath path = ProbePath::Slot;
    if (wcscmp(pathText, L"slot") == 0) {
        path = ProbePath::Slot;
    } else if (wcscmp(pathText, L"page") == 0) {
        path = ProbePath::Page;
    } else {
        PrintUsage();
        return 1;
    }

    unsigned int durationSeconds = 900;
    unsigned int cycles = 0;
    unsigned int ackDelayMs = kDefaultAckDelayMs;
    unsigned int cycleIntervalSeconds = kDefaultCycleIntervalSeconds;
    if (argc > argIndex) {
        durationSeconds = _wtoi(argv[argIndex]);
        if (durationSeconds == 0) {
            PrintUsage();
            return 1;
        }
    }
    if (argc > argIndex + 1) {
        cycles = _wtoi(argv[argIndex + 1]);
    }
    if (argc > argIndex + 2) {
        ackDelayMs = _wtoi(argv[argIndex + 2]);
    }
    if (argc > argIndex + 3) {
        cycleIntervalSeconds = _wtoi(argv[argIndex + 3]);
    }
    if (ackDelayMs > 60000 || (cycles != 0 && cycleIntervalSeconds == 0)) {
        PrintUsage();
        return 1;
    }

    Runtime runtime;
    runtime.Path = path;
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

    if (!InitializeMedia(&runtime)) {
        fwprintf(stderr, L"allocate 1 GiB media failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 4;
    }
    if (runtime.Path == ProbePath::Page) {
        wprintf(
            L"media=1 GiB pagefile-backed section handle=%llu pages pre-faulted\n",
            static_cast<unsigned long long>(
                reinterpret_cast<ULONG_PTR>(runtime.MediaSection)));
    } else {
        wprintf(L"media=1 GiB regular committed memory, pages pre-faulted\n");
    }

    if (!SendHeartbeat(&runtime) || !CreateDisk(&runtime)) {
        fwprintf(stderr, L"create disk failed: %lu\n", GetLastError());
        Cleanup(&runtime);
        return 5;
    }
    wprintf(
        L"path=%ls disk=%lu size=1 GiB sector=512 read_split=%lu name=%ls\n",
        path == ProbePath::Page ? L"page" : L"slot",
        static_cast<unsigned long>(kDiskHandle),
        static_cast<unsigned long>(
            path == ProbePath::Slot ? kMaximumTransfer : 0),
        path == ProbePath::Page ? L"Layer2 PageProbe" : L"Layer2 SlotProbe");

    const ULONG workerCount =
        path == ProbePath::Page ? 1 : kWorkerCount;
    runtime.CompletionPort = CreateIoCompletionPort(
        runtime.Control,
        nullptr,
        0,
        workerCount);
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
    if (path == ProbePath::Slot) {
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

    for (ULONG index = 0; index < workerCount; ++index) {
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
        L"ready path=%ls disk=%lu read_workers=%lu write_workers=%lu "
        L"batch_slots=%lu workers=%lu duration=%u seconds cycles=%u "
        L"ack_delay_ms=%u cycle_interval=%u seconds\n",
        path == ProbePath::Page ? L"page" : L"slot",
        static_cast<unsigned long>(kDiskHandle),
        static_cast<unsigned long>(path == ProbePath::Slot ? kReadWorkers : 0),
        static_cast<unsigned long>(path == ProbePath::Slot ? kWriteWorkers : 0),
        static_cast<unsigned long>(kBatchSlots),
        static_cast<unsigned long>(workerCount),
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
