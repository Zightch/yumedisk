#include "probe.h"
#include <stdio.h>

Runtime* gRuntime = nullptr;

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
bool RunCreateRemoveCycle(Runtime* runtime, UINT32 cycleIndex)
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

DWORD WINAPI CompletionWorker(void* context)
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

BOOL WINAPI ConsoleHandler(DWORD controlType)
{
    if ((controlType == CTRL_C_EVENT || controlType == CTRL_BREAK_EVENT ||
         controlType == CTRL_CLOSE_EVENT) && gRuntime != nullptr) {
        SetEvent(gRuntime->StopEvent);
        return TRUE;
    }
    return FALSE;
}

void PrintCounters(const Runtime& runtime)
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

void Cleanup(Runtime* runtime)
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
