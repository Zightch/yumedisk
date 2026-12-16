#pragma once

#include "../core/defs.h"

VOID
ControlRuntimeInitialize(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeTeardown(
    _In_ PCONTROL_RUNTIME Runtime);

NTSTATUS
ControlRuntimeAdmitInFlight(
    _In_ PCONTROL_SESSION Session);

VOID
ControlRuntimeReleaseInFlight(
    _In_ PCONTROL_RUNTIME Runtime);

PCONTROL_SLOT
ControlSlotAcquire(
    _In_ PCONTROL_RUNTIME Runtime);

VOID
ControlSlotPublish(
    _Inout_ PCONTROL_SLOT Slot,
    _In_ ULONG64 Token);

VOID
ControlSlotReturn(
    _Inout_ PCONTROL_SLOT Slot);
