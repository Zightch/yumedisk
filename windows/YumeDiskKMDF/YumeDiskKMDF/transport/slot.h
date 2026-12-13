#pragma once

#include "../core/defs.h"

/*
 * Endpoint submissions. The submit routine returns STATUS_PENDING when the
 * miniport kept the token and will call the completion routine exactly once;
 * any other value means the command was settled inside the call. A completion
 * can run before the submit returns, so the submitter never touches the slot
 * object after the call.
 */
NTSTATUS
ControlSlotSubmit(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information);

/* WatchUnitStop: no application request, the completion feeds the disk. The
   create transaction passes the generation it owns; a mismatched row is not
   armed. */
NTSTATUS
ControlSlotSubmitWatch(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/*
 * Synchronous control command through the attached endpoint, bypassing the
 * StorPort IOCTL queue. Used by RemoveUnit: the queue can still hold the
 * system SRBs the command is about to sweep, so the stop must not be queued
 * behind them. *Submitted reports whether the endpoint was used; FALSE means
 * the caller may fall back to the StorPort path. The command must settle
 * inside the call, so a PENDING result is a protocol error.
 */
NTSTATUS
ControlSlotSubmitControl(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _Out_ BOOLEAN *Submitted);

VOID
ControlSlotComplete(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ LONG Status);
