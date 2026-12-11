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
    _In_ PCONTROL_RUNTIME Runtime)
{
    return (Runtime->InFlightRequests == 0) &&
           (Runtime->PendingSlots == 0) &&
           (Runtime->ActiveSlots == 0);
}

static
VOID
ControlRuntimeSignalIfDrained(
    _In_ PCONTROL_RUNTIME Runtime)
{
    /*
     * Every decrement calls this after the decrement. InterlockedDecrement is
     * a full barrier, so the reads below follow it; when a decrement leaves
     * all three counters at zero the other counters reached zero before it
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
    _In_ PCONTROL_RUNTIME Runtime)
{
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

    return STATUS_SUCCESS;
}

VOID
ControlRuntimeTeardown(
    _In_ PCONTROL_RUNTIME Runtime)
{
    LIST_ENTRY freed;
    KIRQL oldIrql;

    InitializeListHead(&freed);
    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    while (!IsListEmpty(&Runtime->FreeSlots)) {
        InsertTailList(&freed, RemoveHeadList(&Runtime->FreeSlots));
    }
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);

    while (!IsListEmpty(&freed)) {
        PCONTROL_SLOT slot;

        slot = CONTAINING_RECORD(RemoveHeadList(&freed), CONTROL_SLOT, Link);
        ControlFree(slot);
    }
    InitializeListHead(&Runtime->FreeSlots);
}

NTSTATUS
ControlRuntimeAdmitSlot(
    _In_ PCONTROL_SESSION Session)
{
    CONTROL_SESSION_STATE state;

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
    _In_ PCONTROL_RUNTIME Runtime)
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
    _In_ PCONTROL_SESSION Session)
{
    CONTROL_SESSION_STATE state;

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
    _In_ PCONTROL_RUNTIME Runtime)
{
    if (InterlockedDecrement(&Runtime->InFlightRequests) == 0) {
        KeSetEvent(&Runtime->InFlightEvent, IO_NO_INCREMENT, FALSE);
    }
    ControlRuntimeSignalIfDrained(Runtime);
}

PCONTROL_SLOT
ControlSlotAcquire(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ ULONG64 Token)
{
    KIRQL oldIrql;
    PLIST_ENTRY entry;
    PCONTROL_SLOT slot = NULL;

    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    if (!IsListEmpty(&Runtime->FreeSlots)) {
        entry = RemoveHeadList(&Runtime->FreeSlots);
        slot = CONTAINING_RECORD(entry, CONTROL_SLOT, Link);
    }
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);

    if (slot == NULL) {
        slot = (PCONTROL_SLOT)ControlAllocate(sizeof(*slot),
                                              CONTROL_TAG_POOL);
        if (slot == NULL) {
            return NULL;
        }
        RtlZeroMemory(slot, sizeof(*slot));
        slot->Runtime = Runtime;
        InitializeListHead(&slot->Link);
    }

    if (Token == 0) {
        Token = (ULONG64)InterlockedIncrement64(&Runtime->NextToken);
        if (Token == 0) {
            Token = (ULONG64)InterlockedIncrement64(&Runtime->NextToken);
        }
    }
    slot->Token = Token;

    return slot;
}

VOID
ControlSlotReturn(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ PCONTROL_SLOT Slot)
{
    KIRQL oldIrql;

    Slot->Request = NULL;
    Slot->Session = NULL;
    Slot->Disk = NULL;
    Slot->DiskGeneration = 0;
    Slot->Information = 0;
    Slot->Kind = ControlSlotReadBatch;

    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    InsertTailList(&Runtime->FreeSlots, &Slot->Link);
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);
}

VOID
ControlRuntimeWaitDrained(
    _In_ PCONTROL_RUNTIME Runtime)
{
    /*
     * The advancer is the completion path that decrements a counter; the
     * decrement that leaves all three at zero sets DrainedEvent. Clear first,
     * then recheck the event and the counters, so a set that lands between
     * the two reads cannot be lost.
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
