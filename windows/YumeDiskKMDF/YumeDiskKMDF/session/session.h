#pragma once

#include "../core/defs.h"

NTSTATUS
ControlSessionOpen(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject);

/* Caller holds the device lock. No waits or WDF completions here. */
VOID ControlSessionSetPowerLocked(_In_ PCONTROL_SESSION Session, _In_ CONTROL_POWER_TRANSITION Power);

VOID ControlSessionCleanup(_In_ PCONTROL_SESSION Session, _In_ PFILE_OBJECT File);

VOID
ControlSessionHeartbeat(
    _In_ PCONTROL_SESSION Session);

CONTROL_SESSION_STATE
ControlSessionGetState(
    _In_ PCONTROL_SESSION Session);

NTSTATUS
ControlSessionStateStatus(
    _In_ CONTROL_SESSION_STATE State);

ULONGLONG
ControlSessionGetId(
    _In_ PCONTROL_SESSION Session);

/* Admission and close election share Session->Lock. Only an external removal
   can still be admitted when the session is broken. */
NTSTATUS ControlSessionBeginOpLocked(_In_ PCONTROL_SESSION Session, _In_ BOOLEAN External);
NTSTATUS ControlSessionBeginOp(_In_ PCONTROL_SESSION Session);
VOID ControlSessionEndOp(_In_ PCONTROL_SESSION Session);

/* Caller holds Session->Lock until it has consumed the row identity. */
PCONTROL_DISK
ControlSessionFindDiskLocked(_In_ PCONTROL_SESSION Session, _In_ ULONG DiskId);

PCONTROL_DISK
ControlSessionFindDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskHandle,
    _Out_opt_ PULONG64 Generation);

NTSTATUS ControlSessionClose(_In_ PCONTROL_SESSION Session);
NTSTATUS ControlSessionRemoveAllDisks(_In_ PCONTROL_SESSION Session);
