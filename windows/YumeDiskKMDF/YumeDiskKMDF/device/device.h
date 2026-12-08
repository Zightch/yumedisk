#pragma once

#include "../core/defs.h"

NTSTATUS
ControlEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit);

/*
 * The per-target event slot: one posted request at a time per target. The
 * reservation is a state-table cell guarded by the target's own lock; it is
 * never held across a miniport call.
 */
BOOLEAN
ControlTargetReserveEventSlot(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ WDFREQUEST Request);

VOID
ControlTargetReleaseEventSlot(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ WDFREQUEST Request);
