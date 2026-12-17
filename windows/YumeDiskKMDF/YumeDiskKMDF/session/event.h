#pragma once

#include "../core/defs.h"

VOID
ControlSessionPostEventSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input);

YUMEDISK_STOP_ROUTINE ControlSessionRequestStop;
YUMEDISK_CONTROL_COMPLETE_ROUTINE ControlSessionCompleteStop;
VOID ControlSessionStopResponse(_In_ PCONTROL_SESSION Session, _In_ WDFREQUEST Request,
                                _In_ PYUMEDISK_MESSAGE Input, _In_ PVOID Output);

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

/* Publish Ready before acknowledging PrepareReady. */
NTSTATUS
ControlSessionPublishReady(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID ControlSessionAbortStopsLocked(_In_ PCONTROL_SESSION Session);
VOID ControlSessionCloseEvents(_In_ PCONTROL_SESSION Session);
