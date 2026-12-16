/* Session->Lock gates synchronous requests. Runtime->Lock protects the free
   list, slot ownership and per-disk completion drains. */
#include "../core/memory.h"
#include "../session/session.h"
#include "runtime.h"

#define CONTROL_TAG_POOL 'PMYD'

VOID
ControlRuntimeInitialize(_In_ PCONTROL_SESSION Session)
{
    PCONTROL_RUNTIME Runtime = &Session->Runtime;
    KeInitializeSpinLock(&Runtime->Lock);
    InitializeListHead(&Runtime->FreeSlots);
    ControlDrainInitialize(&Runtime->InFlight, &Session->Lock);
    Runtime->NextToken = 0;
}

VOID
ControlRuntimeTeardown(_In_ PCONTROL_RUNTIME Runtime)
{
    /* Unpublished initialization failure or a closed and drained session. */
    NT_ASSERT(Runtime->InFlight.Count == 0);
    while (!IsListEmpty(&Runtime->FreeSlots)) {
        PLIST_ENTRY entry = RemoveHeadList(&Runtime->FreeSlots);
        ControlFree(CONTAINING_RECORD(entry, CONTROL_SLOT, Link));
    }
}

NTSTATUS
ControlRuntimeAdmitInFlight(_In_ PCONTROL_SESSION Session)
{
    KIRQL oldIrql;
    CONTROL_SESSION_STATE state;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    state = Session->State;
    if (state == ControlSessionActive) {
        ControlDrainAcquireLocked(&Session->Runtime.InFlight);
    }
    KeReleaseSpinLock(&Session->Lock, oldIrql);
    return ControlSessionStateStatus(state);
}

VOID
ControlRuntimeReleaseInFlight(_In_ PCONTROL_RUNTIME Runtime)
{
    ControlDrainRelease(&Runtime->InFlight);
}

PCONTROL_SLOT
ControlSlotAcquire(_In_ PCONTROL_RUNTIME Runtime)
{
    KIRQL oldIrql;
    PCONTROL_SLOT slot;

    KeAcquireSpinLock(&Runtime->Lock, &oldIrql);
    if (!IsListEmpty(&Runtime->FreeSlots)) {
        PLIST_ENTRY entry = RemoveHeadList(&Runtime->FreeSlots);
        KeReleaseSpinLock(&Runtime->Lock, oldIrql);
        return CONTAINING_RECORD(entry, CONTROL_SLOT, Link);
    }
    KeReleaseSpinLock(&Runtime->Lock, oldIrql);

    slot = (PCONTROL_SLOT)ControlAllocate(sizeof(*slot), CONTROL_TAG_POOL);
    if (slot != NULL) {
        slot->Runtime = Runtime;
        slot->Token = 0;
    }
    return slot;
}

VOID
ControlSlotPublish(_Inout_ PCONTROL_SLOT Slot, _In_ ULONG64 Token)
{
    PCONTROL_RUNTIME runtime = Slot->Runtime;
    KIRQL oldIrql;

    /* SubmitRefs holds the endpoint until after publication and submission.
       Removal drains those references before waiting for SlotRefs. */
    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    NT_ASSERT((Slot->Token == 0) && (Token != 0));
    Slot->Token = Token;
    ControlDrainAcquireLocked(&Slot->Disk->SlotRefs);
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
}

VOID
ControlSlotReturn(_Inout_ PCONTROL_SLOT Slot)
{
    PCONTROL_RUNTIME runtime = Slot->Runtime;
    KIRQL oldIrql;

    /* Release the pin under the same lock as reuse. Do not inspect Slot
       or its disk after dropping this lock. */
    KeAcquireSpinLock(&runtime->Lock, &oldIrql);
    NT_ASSERT(Slot->Token == 0);
    InsertTailList(&runtime->FreeSlots, &Slot->Link);
    ControlDrainReleaseLocked(&Slot->Disk->SlotRefs);
    KeReleaseSpinLock(&runtime->Lock, oldIrql);
}
