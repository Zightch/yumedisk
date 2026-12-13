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
           (Runtime->PendingSlots == 0);
}

static
VOID
ControlRuntimeSignalIfDrained(
    _In_ PCONTROL_RUNTIME Runtime)
{
    /*
     * Every decrement calls this after the decrement. InterlockedDecrement is
     * a full barrier, so the reads below follow it; when a decrement leaves
     * both counters at zero the other counter reached zero before it and is
     * observed here, so the final state always produces one KeSetEvent.
     * Admissions stop before the close path waits, so no counter can rise
     * again once this fires.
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
    InitializeListHead(&Runtime->ActiveSlots);

    KeInitializeEvent(&Runtime->DrainedEvent, NotificationEvent, FALSE);

    Runtime->InFlightRequests = 0;
    Runtime->PendingSlots = 0;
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
    (void)InterlockedDecrement(&Runtime->PendingSlots);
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
    (void)InterlockedDecrement(&Runtime->InFlightRequests);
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

    /*
     * Publish the slot into the active table with its token and the two state
     * bits in one critical section. A reuse can only happen after the previous
     * incarnation was claimed and returned; a late completion still holding
     * the old token is rejected by the token check under this same lock.
     */
    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    slot->Token = Token;
    slot->Submitted = FALSE;
    slot->Settled = FALSE;
    InsertTailList(&Runtime->ActiveSlots, &slot->Link);
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);

    return slot;
}

VOID
ControlSlotReturn(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ PCONTROL_SLOT Slot)
{
    KIRQL oldIrql;

    /*
     * A completion that captured this object earlier must not see a live
     * owner after it is back on the free list. Settled stays TRUE until the
     * next acquire resets it, and every claim validates under RuntimeLock.
     */
    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    Slot->Request = NULL;
    Slot->Session = NULL;
    Slot->Disk = NULL;
    Slot->DiskGeneration = 0;
    Slot->Information = 0;
    Slot->Kind = ControlSlotReadBatch;
    Slot->Submitted = FALSE;
    InsertTailList(&Runtime->FreeSlots, &Slot->Link);
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);
}

VOID
ControlRuntimeWaitDrained(
    _In_ PCONTROL_RUNTIME Runtime)
{
    /*
     * The advancer is the completion path that decrements a counter; the
     * decrement that leaves both at zero sets DrainedEvent. Clear first,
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
