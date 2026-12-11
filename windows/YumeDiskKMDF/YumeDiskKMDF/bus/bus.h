#pragma once

#include "../core/defs.h"

NTSTATUS
ControlBusInitialize(
    _In_ PCONTROL_DEVICE Device);

VOID
ControlBusTeardown(
    _In_ PCONTROL_DEVICE Device);

/* Enqueued by EvtDevicePrepareHardware; signals BusStartedEvent and reports
   any child that was waiting for the bus to be started. */
VOID
ControlBusStartWorkItem(
    _In_ PCONTROL_DEVICE Device);

/* Block until the start work item has run. PASSIVE only. */
VOID
ControlBusWaitStarted(
    _In_ PCONTROL_DEVICE Device);

/* Arm the delayed start observation for a freshly reported child. */
VOID
ControlBusArmStartWatch(
    _In_ PCONTROL_DEVICE Device);

NTSTATUS
ControlBusReportChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk);

VOID
ControlBusRemoveChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk);

VOID
ControlBusRemoveAllChildren(
    _In_ PCONTROL_DEVICE Device);

/* Child PDO cleanup: the observation point for both our own removals and an
   external disable/remove. */
VOID
ControlBusChildCleanup(
    _In_ WDFOBJECT Object);

NTSTATUS
ControlEvtChildListCreateDevice(
    _In_ WDFCHILDLIST ChildList,
    _In_ PWDF_CHILD_IDENTIFICATION_DESCRIPTION_HEADER IdentificationDescription,
    _In_ PWDFDEVICE_INIT ChildInit);
