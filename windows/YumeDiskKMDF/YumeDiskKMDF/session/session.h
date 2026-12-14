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
    _In_ ULONG DiskHandle,
    _Out_opt_ PULONG64 Generation);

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

/* True when a lifecycle record for this disk id is still unconsumed. The
   caller holds Session->Lock. */
BOOLEAN
ControlSessionPendingEventLocked(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId);

/* Commit point: publishes Ready and delivers records cached while the row was
   Configuring under the same lock. */
NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/* Drops pending records for a disk id that will never be published. */
VOID
ControlSessionDropPending(
    _In_ PCONTROL_SESSION Session,
    _In_ ULONG DiskId);

/* Delivers a cached lifecycle record to a waiting application slot after a row
   was released; the phase filter no longer skips it. */
VOID
ControlSessionDeliverReleasedPending(
    _In_ PCONTROL_SESSION Session);

/* Phase bookkeeping for a StopRequest record; caller holds Session->Lock. */
VOID
ControlSessionNoteStopRequest(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ const YUMEDISK_DISK_EVENT *Record);

/* RemoveAllDisks: cold-removes every row this session owns (or runs the close
   election when the CLOSE flag is set). Output is the application's output
   buffer, retrieved by the IOCTL entry before this call. */
VOID
ControlSessionRemoveAllDisks(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output);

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
