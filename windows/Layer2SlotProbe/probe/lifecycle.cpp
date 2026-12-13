#include "probe.h"
#include <stdio.h>

Runtime* gRuntime = nullptr;

static const wchar_t* PathName(ProbePath path)
{
    return path == ProbePath::Page ? L"page" : L"slot";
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

/* Remove and re-create the same disk handle. The session event slot stays
   armed across the cycle; the quiet window after re-create checks that no
   stale StopRequest or DeviceRemoved record from the removed instance was
   delivered. */
bool RunCreateRemoveCycle(Runtime* runtime, UINT32 cycleIndex)
{
    wprintf(
        L"cycle=%lu disk=%lu remove=begin\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kDiskHandle));
    fflush(stdout);
    runtime->Paused.store(true, std::memory_order_release);

    if (!RemoveDisk(runtime)) {
        wprintf(
            L"cycle=%lu disk=%lu remove=failed error=%lu\n",
            static_cast<unsigned long>(cycleIndex),
            static_cast<unsigned long>(kDiskHandle),
            static_cast<unsigned long>(GetLastError()));
        runtime->Paused.store(false, std::memory_order_release);
        return false;
    }

    DWORD idleTimeoutMs = kOperationIdleTimeoutMs;
    if (runtime->AckDelayMs + 2000 > idleTimeoutMs) {
        idleTimeoutMs = runtime->AckDelayMs + 2000;
    }
    if (!WaitAllOperationsIdle(runtime, idleTimeoutMs)) {
        /* Any batch IOCTL the remove path did not settle is cancelled so the
           new instance never inherits an operation that still owns its
           OVERLAPPED. The session event slot is left armed. */
        for (const auto& operation : runtime->Operations) {
            if (operation->State != OperationState::EventSlot &&
                operation->Posted.load(std::memory_order_acquire)) {
                CancelIoEx(runtime->Control, &operation->Overlapped);
            }
        }
        if (!WaitAllOperationsIdle(runtime, idleTimeoutMs)) {
            wprintf(
                L"cycle=%lu disk=%lu operations_idle=timeout\n",
                static_cast<unsigned long>(cycleIndex),
                static_cast<unsigned long>(kDiskHandle));
            return false;
        }
    }
    wprintf(
        L"cycle=%lu disk=%lu remove=ok operations_idle=ok\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kDiskHandle));

    if (!CreateDisk(runtime)) {
        wprintf(
            L"cycle=%lu disk=%lu create=failed error=%lu\n",
            static_cast<unsigned long>(cycleIndex),
            static_cast<unsigned long>(kDiskHandle),
            static_cast<unsigned long>(GetLastError()));
        return false;
    }

    /* Acks built against the removed instance no longer refer to a live event.
       Drop them and start the new instance with empty batches. */
    for (const auto& operation : runtime->Operations) {
        operation->ReadPending.clear();
        operation->WritePending.clear();
        operation->NotReadyRetries = 0;
    }

    runtime->Paused.store(false, std::memory_order_release);
    const UINT64 eventsBefore = runtime->Events.load(std::memory_order_relaxed);
    for (const auto& operation : runtime->Operations) {
        /* The session event slot was never paused; only the disk batches are
           re-posted on the new instance. */
        if (operation->State == OperationState::EventSlot) {
            continue;
        }
        if (!ResumeOperation(operation.get())) {
            wprintf(
                L"cycle=%lu disk=%lu repost=failed error=%lu\n",
                static_cast<unsigned long>(cycleIndex),
                static_cast<unsigned long>(kDiskHandle),
                static_cast<unsigned long>(GetLastError()));
            return false;
        }
    }

    /* A stale record would complete the still-pending event slot right away.
       Leave the new instance quiet for a short window and check that no event
       arrived on its own. */
    Sleep(250);
    const UINT64 eventsAfter = runtime->Events.load(std::memory_order_relaxed);
    const bool eventClean =
        eventsAfter == eventsBefore && !ShouldStop(runtime);

    runtime->Cycles.store(cycleIndex, std::memory_order_relaxed);
    wprintf(
        L"cycle=%lu disk=%lu create=ok instance_reset=behavioral "
        L"event_reset=%s repost=ok\n",
        static_cast<unsigned long>(cycleIndex),
        static_cast<unsigned long>(kDiskHandle),
        eventClean ? L"verified" : L"unexpected_event");
    fflush(stdout);
    return eventClean;
}

static bool IsNotReadyFailure(
    DWORD error,
    const Operation* operation,
    DWORD transferred)
{
    if (error == ERROR_NOT_READY) {
        return true;
    }
    if (transferred >= sizeof(YUMEDISK_HEADER)) {
        auto* header = reinterpret_cast<const YUMEDISK_HEADER*>(
            operation->Output.data());
        if (header->Status == kStatusDeviceNotReady) {
            return true;
        }
    }
    return false;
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
            const DWORD error = GetLastError();
            if (ShouldStop(runtime)) {
                continue;
            }
            if (runtime->Paused.load(std::memory_order_acquire)) {
                /* Disk batches are re-posted by the cycle path once the new
                   instance is up. The session event slot is not part of that
                   loop, so a failure in the remove/create window must keep it
                   armed; dropping it would silently lose every later event. */
                if (operation->State == OperationState::EventSlot) {
                    Sleep(10);
                    if (!ResumeOperation(operation)) {
                        runtime->Errors.fetch_add(1, std::memory_order_relaxed);
                        SetEvent(runtime->StopEvent);
                    }
                }
                continue;
            }

            /* D1: CreateDisk can return before the SCSI unit is Ready. Retry
               the first batches for a bounded window instead of failing the
               run on DEVICE_NOT_READY. */
            if (IsNotReadyFailure(error, operation, transferred) &&
                operation->NotReadyRetries < kMaxNotReadyRetries) {
                operation->NotReadyRetries++;
                runtime->NotReadyRetries.fetch_add(1, std::memory_order_relaxed);
                Sleep(kNotReadyRetryDelayMs);
                if (!ResumeOperation(operation)) {
                    runtime->Errors.fetch_add(1, std::memory_order_relaxed);
                    SetEvent(runtime->StopEvent);
                }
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

        operation->NotReadyRetries = 0;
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
        L"path=%ls read_events=%llu read_bytes=%llu write_slots=%llu "
        L"write_bytes=%llu stop_acks=%llu delayed_acks=%llu cycles=%llu "
        L"not_ready_retries=%llu errors=%llu\n",
        PathName(runtime.Path),
        static_cast<unsigned long long>(runtime.ReadEvents.load()),
        static_cast<unsigned long long>(runtime.ReadBytes.load()),
        static_cast<unsigned long long>(runtime.WriteSlots.load()),
        static_cast<unsigned long long>(runtime.WriteBytes.load()),
        static_cast<unsigned long long>(runtime.StopAcks.load()),
        static_cast<unsigned long long>(runtime.DelayedAcks.load()),
        static_cast<unsigned long long>(runtime.Cycles.load()),
        static_cast<unsigned long long>(runtime.NotReadyRetries.load()),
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
        if (runtime->Path == ProbePath::Slot) {
            FlushWriteAcks(runtime);
        }
        /* The section must outlive the miniport's view, so the disk goes first. */
        RemoveDisk(runtime);
        CloseHandle(runtime->Control);
        runtime->Control = INVALID_HANDLE_VALUE;
    }
    if (runtime->CompletionPort != nullptr) {
        CloseHandle(runtime->CompletionPort);
        runtime->CompletionPort = nullptr;
    }
    ReleaseMedia(runtime);
    if (runtime->StopEvent != nullptr) {
        CloseHandle(runtime->StopEvent);
        runtime->StopEvent = nullptr;
    }
}
