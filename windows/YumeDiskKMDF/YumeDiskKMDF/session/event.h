#pragma once

#include "../core/defs.h"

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

VOID
ControlSessionEventComplete(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ NTSTATUS Status);

VOID ControlSessionCloseEvents(_In_ PCONTROL_SESSION Session);
