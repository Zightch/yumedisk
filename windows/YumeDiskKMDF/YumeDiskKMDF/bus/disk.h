#pragma once

#include "../core/defs.h"

/* Initialize the permanent row resources before session publication. */
NTSTATUS
ControlDiskInitialize(_Inout_ PCONTROL_DISK Disk, _In_ PCONTROL_SESSION Session,
                      _In_ WDFFILEOBJECT FileObject);

/* Session->Lock protects the endpoint, phase and stop kind. */
static inline BOOLEAN ControlDiskHasEndpointLocked(_In_ const CONTROL_DISK *Disk)
{
    return (Disk->Endpoint.Submit != NULL) && (Disk->Endpoint.Context != 0);
}

static inline BOOLEAN ControlDiskIsPublishedLocked(_In_ const CONTROL_DISK *Disk)
{
    return Disk->Phase == ControlDiskReady;
}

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

/* Closing inherits all remaining rows after draining the control operations. */
NTSTATUS
ControlDiskRemoveAll(_In_ PCONTROL_SESSION Session, _In_ BOOLEAN Closing);

/* Child cleanup and a failed watch can both observe an external removal. */
VOID ControlDiskExternalRemovalLocked(_Inout_ PCONTROL_DISK Disk);
VOID ControlDiskWatchComplete(_Inout_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                              _In_ NTSTATUS Status);

/* Cancel only an undecided handshake. Preserve a committed result. */
VOID
ControlDiskCancelPrepare(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlDiskPrepareArrive(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ WDFREQUEST Request);

VOID
ControlDiskForwardSync(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ WDFREQUEST Request,
    _In_ PVOID Output);

PVOID
ControlDiskBuildForward(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ ULONG InputSize);
