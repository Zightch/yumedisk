#include "probe.h"
#include <stdio.h>

bool PostEventSlot(Operation* operation)
{
    Runtime* runtime = operation->Owner;
    /* The event slot is session-level: keep it armed across a disk
       remove/create cycle. Only shutdown stops re-posting it. */
    if (ShouldStop(runtime)) {
        return true;
    }

    const UINT64 txId = runtime->NextTxId.fetch_add(1, std::memory_order_relaxed);
    BuildMessage(
        operation->Request,
        YumeDiskCommandPostEventSlot,
        runtime->SessionId,
        txId,
        0,
        sizeof(YUMEDISK_SUBMIT_EVENT_SLOT));
    auto* submit = reinterpret_cast<PYUMEDISK_SUBMIT_EVENT_SLOT>(
        reinterpret_cast<PYUMEDISK_MESSAGE>(operation->Request.data())->Payload);
    submit->Slot.SessionId = runtime->SessionId;
    submit->Slot.SlotId = txId;
    submit->Slot.DiskHandle = 0;
    submit->Slot.Reserved0 = 0;
    submit->Slot.KernelVa = 0;
    submit->Slot.Capacity = 0;
    submit->Slot.Flags = 0;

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
    case YumeDiskDiskEventStopRequest:
    {
        const UINT32 attempt = eventRecord->Flags;
        const bool delayed =
            runtime->AckDelayMs != 0 &&
            runtime->FirstStopDelayPending.exchange(false);
        wprintf(
            L"event=StopRequest disk=%lu attempt=%lu status=0x%08lX delayed=%lu\n",
            static_cast<unsigned long>(eventRecord->DiskHandle),
            static_cast<unsigned long>(attempt),
            static_cast<unsigned long>(eventRecord->Status),
            delayed ? 1ul : 0ul);

        if (delayed) {
            /* The driver waits 3 seconds for the ack. Sleeping past that
               window makes the driver discard the event and reject the late
               ack; the next START STOP UNIT takes a new attempt and is
               answered immediately. */
            wprintf(
                L"delayed_ack begin disk=%lu attempt=%lu delay_ms=%lu "
                L"expected_driver_timeout_ms=3000\n",
                static_cast<unsigned long>(eventRecord->DiskHandle),
                static_cast<unsigned long>(attempt),
                static_cast<unsigned long>(runtime->AckDelayMs));
            WaitBeforeLateAck(runtime, runtime->AckDelayMs);
        }

        LONG responseStatus = kStatusInvalidParameter;
        if (SendStopResponse(runtime, attempt, &responseStatus)) {
            runtime->StopAcks.fetch_add(1, std::memory_order_relaxed);
            if (delayed) {
                runtime->DelayedAcks.fetch_add(1, std::memory_order_relaxed);
            }
            wprintf(
                L"stop_response disk=%lu attempt=%lu delayed=%lu "
                L"result=committed status=0x%08lX\n",
                static_cast<unsigned long>(eventRecord->DiskHandle),
                static_cast<unsigned long>(attempt),
                delayed ? 1ul : 0ul,
                static_cast<unsigned long>(responseStatus));
        } else {
            runtime->Errors.fetch_add(1, std::memory_order_relaxed);
            wprintf(
                L"stop_response disk=%lu attempt=%lu delayed=%lu "
                L"result=rejected status=0x%08lX error=%lu\n",
                static_cast<unsigned long>(eventRecord->DiskHandle),
                static_cast<unsigned long>(attempt),
                delayed ? 1ul : 0ul,
                static_cast<unsigned long>(responseStatus),
                static_cast<unsigned long>(GetLastError()));
        }
        return PostEventSlot(operation);
    }

    case YumeDiskDiskEventDeviceRemoved:
        wprintf(
            L"event=DeviceRemoved disk=%lu\n",
            static_cast<unsigned long>(eventRecord->DiskHandle));
        fflush(stdout);
        SetEvent(runtime->StopEvent);
        return true;

    case YumeDiskDiskEventReserved0:
    default:
        wprintf(
            L"event=unknown kind=%lu disk=%lu\n",
            static_cast<unsigned long>(eventRecord->EventKind),
            static_cast<unsigned long>(eventRecord->DiskHandle));
        return PostEventSlot(operation);
    }
}
