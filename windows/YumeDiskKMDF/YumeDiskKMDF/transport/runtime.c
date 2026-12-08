/*++
    transport/runtime.c - admission counters and the async slot pool.

    Admission is the atomic handshake the close path relies on: the state is
    read, the reference is taken, the state is read again. The close owner
    flips Active -> Closing before it waits, so a submission that raced the
    flip releases its reference and fails with zero side effects.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../session/session.h"
#include "runtime.h"

static
BOOLEAN
ControlRuntimeIsDrained(
    _In_ PCTRL_RUNTIME Runtime)
{
    return (Runtime->InFlightRequests == 0) &&
           (Runtime->PendingSlots == 0) &&
           (Runtime->ActiveSlots == 0);
}

static
VOID
ControlRuntimeSignalIfDrained(
    _In_ PCTRL_RUNTIME Runtime)
{
    /*
     * Every decrement calls this after the decrement. InterlockedDecrement is
     * a full barrier, so the reads below follow it; when a decrement leaves
     * all three counters at zero, the other counters reached zero before it
     * and are observed here, so the final state always produces one
     * KeSetEvent. Admissions stop before the close path waits, so no counter
     * can rise again once this fires.
     */
    if (ControlRuntimeIsDrained(Runtime)) {
        KeSetEvent(&Runtime->DrainedEvent, IO_NO_INCREMENT, FALSE);
    }
}

NTSTATUS
ControlRuntimeInitialize(
    _In_ PCTRL_RUNTIME Runtime)
{
    ULONG index;
    CTRL_SLOT *slots;

    KeInitializeSpinLock(&Runtime->Lock);
    InitializeListHead(&Runtime->FreeSlots);

    KeInitializeEvent(&Runtime->InFlightEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Runtime->SlotsEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Runtime->ActiveEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Runtime->DrainedEvent, NotificationEvent, FALSE);

    Runtime->InFlightRequests = 0;
    Runtime->PendingSlots = 0;
    Runtime->ActiveSlots = 0;
    Runtime->NextToken = 0;

    Runtime->MiniportFileObject = NULL;
    Runtime->MiniportDeviceObject = NULL;

    Runtime->SlotCount = CONTROL_SLOT_POOL_SIZE;
    slots = ControlAllocate(sizeof(CTRL_SLOT) * CONTROL_SLOT_POOL_SIZE,
                            CONTROL_TAG_POOL);
    if (slots == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Runtime->SlotPool = slots;

    for (index = 0; index < Runtime->SlotCount; index++) {
        CTRL_SLOT *slot = &slots[index];

        slot->Runtime = Runtime;
        slot->Session = NULL;
        slot->Request = NULL;
        slot->Token = 0;
        slot->Information = 0;
        slot->TargetId = 0;
        slot->EventSlot = FALSE;
        InitializeListHead(&slot->Link);
        InsertTailList(&Runtime->FreeSlots, &slot->Link);
    }

    return STATUS_SUCCESS;
}

VOID
ControlRuntimeTeardown(
    _In_ PCTRL_RUNTIME Runtime)
{
    if (Runtime->SlotPool != NULL) {
        ControlFree(Runtime->SlotPool);
        Runtime->SlotPool = NULL;
    }
    Runtime->SlotCount = 0;
    InitializeListHead(&Runtime->FreeSlots);
}

NTSTATUS
ControlRuntimeAdmitSlot(
    _In_ PCTRL_SESSION Session)
{
    CTRL_SESSION_STATE state;

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        return ControlSessionStateStatus(state);
    }

    InterlockedIncrement(&Session->Runtime.PendingSlots);
    InterlockedIncrement(&Session->Runtime.ActiveSlots);

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        ControlRuntimeReleaseSlot(&Session->Runtime);
        return ControlSessionStateStatus(state);
    }

    return STATUS_SUCCESS;
}

VOID
ControlRuntimeReleaseSlot(
    _In_ PCTRL_RUNTIME Runtime)
{
    if (InterlockedDecrement(&Runtime->PendingSlots) == 0) {
        KeSetEvent(&Runtime->SlotsEvent, IO_NO_INCREMENT, FALSE);
    }
    ControlRuntimeSignalIfDrained(Runtime);
    if (InterlockedDecrement(&Runtime->ActiveSlots) == 0) {
        KeSetEvent(&Runtime->ActiveEvent, IO_NO_INCREMENT, FALSE);
    }
    ControlRuntimeSignalIfDrained(Runtime);
}

NTSTATUS
ControlRuntimeAdmitInFlight(
    _In_ PCTRL_SESSION Session)
{
    CTRL_SESSION_STATE state;

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        return ControlSessionStateStatus(state);
    }

    InterlockedIncrement(&Session->Runtime.InFlightRequests);

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        return ControlSessionStateStatus(state);
    }

    return STATUS_SUCCESS;
}

VOID
ControlRuntimeReleaseInFlight(
    _In_ PCTRL_RUNTIME Runtime)
{
    if (InterlockedDecrement(&Runtime->InFlightRequests) == 0) {
        KeSetEvent(&Runtime->InFlightEvent, IO_NO_INCREMENT, FALSE);
    }
    ControlRuntimeSignalIfDrained(Runtime);
}

CTRL_SLOT *
ControlSlotAcquire(
    _In_ PCTRL_RUNTIME Runtime)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    CTRL_SLOT *slot = NULL;

    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    if (!IsListEmpty(&Runtime->FreeSlots)) {
        entry = RemoveHeadList(&Runtime->FreeSlots);
        slot = CONTAINING_RECORD(entry, CTRL_SLOT, Link);
    }
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);

    if (slot != NULL) {
        slot->Token = (ULONG64)InterlockedIncrement64(&Runtime->NextToken);
        if (slot->Token == 0) {
            slot->Token = (ULONG64)InterlockedIncrement64(&Runtime->NextToken);
        }
    }

    return slot;
}

VOID
ControlSlotReturn(
    _In_ PCTRL_RUNTIME Runtime,
    _In_ PCTRL_SLOT Slot)
{
    KIRQL oldIrql;

    Slot->Request = NULL;
    Slot->Session = NULL;
    Slot->Information = 0;
    Slot->TargetId = 0;
    Slot->EventSlot = FALSE;

    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    InsertTailList(&Runtime->FreeSlots, &Slot->Link);
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);
}

VOID
ControlRuntimeWaitDrained(
    _In_ PCTRL_RUNTIME Runtime)
{
    /*
     * The advancer is the completion path that decrements a counter; the
     * decrement that leaves all three at zero sets DrainedEvent. Clear first,
     * then recheck both the event and the counters, so a set that lands
     * between the two reads cannot be lost.
     */
    for (;;) {
        if (ControlRuntimeIsDrained(Runtime)) {
            return;
        }
        KeClearEvent(&Runtime->DrainedEvent);
        if (ControlRuntimeIsDrained(Runtime)) {
            return;
        }
        KeWaitForSingleObject(&Runtime->DrainedEvent,
                              Executive,
                              KernelMode,
                              FALSE,
                              NULL);
    }
}
