#include "probe.h"
#include <stdio.h>

bool PostEventSlot(Operation* operation)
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

bool HandleEventSlotCompletion(Operation* operation)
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
