#pragma once

#include "../core/defs.h"

/* CreateDisk: validate, report the child, wait for its start report (which
   carries the control endpoint), configure the unit and arm the unit watch.
   Output is the application's output buffer, retrieved by the IOCTL entry
   before this call. */
VOID
ControlDiskCreate(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

/* RemoveDisk: cold removal of the disk node named by Header.DiskHandle.
   Output is the application's output buffer, retrieved by the IOCTL entry
   before this call. */
VOID
ControlDiskRemove(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

/*
 * Cold removal: claim the row, then run the teardown pipeline (order in
 * docs/protocols/driver-app/close-invariants.md §2.1): wait SubmitRefs, stop
 * the unit directly, revoke this disk's slots, detach, close the endpoint,
 * remove the child and wait for it to go away. Generation is the owner token
 * captured by the caller; a mismatched row is not touched. Returns the first
 * RemoveUnit/Detach failure after finishing the rest of the cleanup.
 */
NTSTATUS
ControlDiskColdRemove(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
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
