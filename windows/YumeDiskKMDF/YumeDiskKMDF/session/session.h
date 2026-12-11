#pragma once

#include "../core/defs.h"

NTSTATUS
ControlSessionOpen(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject);

/* Single close path for the file cleanup entry and the heartbeat watchdog. */
VOID
ControlSessionClose(
    _In_ PCONTROL_SESSION Session);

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

PCONTROL_DISK
ControlSessionFindDisk(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskHandle);

VOID
ControlSessionPostEventSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

VOID
ControlSessionArmEvents(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionDeliverEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record);

VOID
ControlSessionCacheEvent(
    _In_ PCONTROL_SESSION Session,
    _In_ const YUMEDISK_DISK_EVENT *Record);

/* Phase bookkeeping for a StopPending record; caller holds Session->Lock. */
VOID
ControlSessionNoteStopPending(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ const YUMEDISK_DISK_EVENT *Record);

VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

VOID
ControlSessionRequestClose(
    _In_ PCONTROL_SESSION Session);

VOID
ControlSessionWatchComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);

VOID
ControlSessionEventComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);
