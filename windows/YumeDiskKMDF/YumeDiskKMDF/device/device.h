#pragma once

#include "../core/defs.h"

/* Create the control/bus device: exclusive file object, parallel control
   queue, device interface and the dynamic child list. */
NTSTATUS
ControlDeviceCreate(
    _In_ PWDFDEVICE_INIT DeviceInit,
    _Out_ WDFDEVICE *Device);

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject);

VOID
ControlEvtDeviceCleanup(
    _In_ WDFOBJECT Object);
