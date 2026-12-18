#pragma once

#include "../core/defs.h"

VOID ControlDeviceSetPower(_In_ PCONTROL_DEVICE Device, _In_ CONTROL_POWER_TRANSITION Power);
VOID ControlDeviceReleaseChildLocked(_In_ PCONTROL_DEVICE Device, _In_ ULONG Slot);
VOID ControlDeviceFinishClose(_In_ PCONTROL_DEVICE Device);

/* Create the control/bus device: one session slot reserved by EvtFileCreate
   (the device itself is not DO_EXCLUSIVE), parallel control queue, device
   interface and the dynamic child list. */
NTSTATUS
ControlDeviceCreate(
    _In_ PWDFDEVICE_INIT DeviceInit);
