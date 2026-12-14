#pragma once

#include "../core/defs.h"

/*
 * Admission is "read state, increment the counter, read state again": the
 * close path flips the state first, so any submission that slipped in before
 * the flip releases its reference and fails. Counters never gate anything by
 * themselves; every decrement re-evaluates the aggregate, and the decrement
 * that leaves both at zero sets DrainedEvent for the close path.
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

/*
 * Complete every still-active slot owner with STATUS_CANCELLED. The caller
 * has already stopped submissions and detached every endpoint, so this is
 * the driver's own guarantee that PendingSlots reaches zero, whether the
 * application closed normally or died without cancelling its batches.
 */
VOID
ControlRuntimeRevokeSlots(
    _In_ PCONTROL_SESSION Session);

/*
 * Per-disk form used by the teardown pipeline after the unit was stopped and
 * SubmitRefs reached zero, before the endpoint is detached: complete this disk's
 * still-active slots so pending application requests cannot hold the child
 * removal open.
 */
VOID
ControlRuntimeRevokeDiskSlots(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlRuntimeWaitDrained(
    _In_ PCONTROL_RUNTIME Runtime);
