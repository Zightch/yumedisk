#pragma once

#include "../core/defs.h"

/*
 * Runtime admission and the slot pool.
 *
 * Admission is "read state, increment the counter, read state again": the
 * close path flips the state first, so any submission that slipped in before
 * the flip releases its reference and fails. Counters never gate anything by
 * themselves; every decrement re-evaluates the aggregate, and the decrement
 * that leaves all three at zero sets DrainedEvent for the close path to wait
 * on.
 */
NTSTATUS
ControlRuntimeInitialize(
    _In_ PCTRL_RUNTIME Runtime);

VOID
ControlRuntimeTeardown(
    _In_ PCTRL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitSlot(
    _In_ PCTRL_SESSION Session);

VOID
ControlRuntimeReleaseSlot(
    _In_ PCTRL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitInFlight(
    _In_ PCTRL_SESSION Session);

VOID
ControlRuntimeReleaseInFlight(
    _In_ PCTRL_RUNTIME Runtime);

CTRL_SLOT *
ControlSlotAcquire(
    _In_ PCTRL_RUNTIME Runtime);

VOID
ControlSlotReturn(
    _In_ PCTRL_RUNTIME Runtime,
    _In_ PCTRL_SLOT Slot);

/*
 * Wait until InFlightRequests, PendingSlots and ActiveSlots are all zero.
 * The advancer is the completion path that decrements a counter; the
 * decrement that leaves all three at zero sets DrainedEvent, and the wait
 * clears first and then rechecks the counters so a set that lands between
 * the two reads cannot be lost.
 */
VOID
ControlRuntimeWaitDrained(
    _In_ PCTRL_RUNTIME Runtime);
