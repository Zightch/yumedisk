#pragma once

#include "../core/defs.h"

NTSTATUS
ControlSessionOpen(
    _In_ PCTRL_SESSION Session,
    _In_ WDFDEVICE Device,
    _In_ WDFFILEOBJECT FileObject);

/*
 * Single close path for both entries (file cleanup and watchdog). The first
 * caller wins the Active -> Closing election and performs the ordered
 * teardown; every other caller waits on CloseDoneEvent, which the owner
 * signals once the session is Closed.
 */
VOID
ControlSessionClose(
    _In_ PCTRL_SESSION Session);

VOID
ControlSessionHeartbeat(
    _In_ PCTRL_SESSION Session);

CTRL_SESSION_STATE
ControlSessionGetState(
    _In_ PCTRL_SESSION Session);

NTSTATUS
ControlSessionStateStatus(
    _In_ CTRL_SESSION_STATE State);

ULONGLONG
ControlSessionGetId(
    _In_ PCTRL_SESSION Session);

/*
 * Session-wide event channel reservation. Only one posted event slot request
 * may be outstanding per session: the first reservation wins and every other
 * caller gets FALSE (the caller answers STATUS_DEVICE_BUSY). Both ends run
 * under SessionLock and are safe at DISPATCH.
 */
BOOLEAN
ControlSessionReserveEventSlot(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request);

VOID
ControlSessionReleaseEventSlot(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request);

/*
 * The result of the last DetachControl this session sent. Callers record it
 * instead of discarding it: a failure means the miniport may still hold the
 * endpoint, and that is the recorded cause for the DEVICE_BUSY the next
 * AttachControl sees.
 */
VOID
ControlSessionRecordDetachStatus(
    _In_ PCTRL_SESSION Session,
    _In_ NTSTATUS Status);

NTSTATUS
ControlSessionGetDetachStatus(
    _In_ PCTRL_SESSION Session);
