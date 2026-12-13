#pragma once

#include "../core/defs.h"

/* CreateDisk: validate, report the child, wait for its start and handshake,
   attach the endpoint, configure the unit and arm the unit watch. */
VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

/* RemoveDisk: cold removal of the disk node named by Header.DiskHandle. */
VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

/*
 * Cold removal: close the unit, cancel in-flight work, detach the endpoint,
 * mark the child missing and wait for the child device to go away when asked.
 * Generation is the owner token captured by the caller; a mismatched row is
 * not touched. Returns the first RemoveUnit/Detach failure after finishing
 * the rest of the cleanup.
 */
NTSTATUS
ControlDiskColdRemove(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ BOOLEAN WaitForChild,
    _In_ BOOLEAN AllowStarting);

/* Safe-eject finalization, run from the disk work item after WatchUnitStop
   completed with STATUS_SUCCESS. */
VOID
ControlDiskFinalizeEject(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/* Generate DeviceRemoved for this disk; delivered or cached by the session.
   Generation is the caller's owner token: a released or reused row emits
   nothing. */
VOID
ControlDiskEmitDeviceRemoved(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);
