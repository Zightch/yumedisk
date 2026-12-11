#pragma once

#include "../core/defs.h"

/*
 * Admission is "read state, increment the counter, read state again": the
 * close path flips the state first, so any submission that slipped in before
 * the flip releases its reference and fails. Counters never gate anything by
 * themselves; every decrement re-evaluates the aggregate, and the decrement
 * that leaves all three at zero sets DrainedEvent for the close path.
 */
NTSTATUS
ControlRuntimeInitialize(
    _In_ PCONTROL_RUNTIME Runtime);

VOID
ControlRuntimeTeardown(
    _In_ PCONTROL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitSlot(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeReleaseSlot(
    _In_ PCONTROL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitInFlight(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeReleaseInFlight(
    _In_ PCONTROL_RUNTIME Runtime);

PCONTROL_SLOT
ControlSlotAcquire(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ ULONG64 Token);

VOID
ControlSlotReturn(
    _In_ PCONTROL_RUNTIME Runtime,
    _In_ PCONTROL_SLOT Slot);

VOID
ControlRuntimeWaitDrained(
    _In_ PCONTROL_RUNTIME Runtime);
