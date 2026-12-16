#pragma once

#include "../core/defs.h"

/*
 * Endpoint submissions. The submit routine returns STATUS_PENDING when the
 * miniport kept the token and will call the completion routine exactly once;
 * any other value means the command was settled inside the call. A completion
 * can run before the submit returns. Arming cancellation must recheck the
 * token under Runtime->Lock before touching the request.
 */
NTSTATUS
ControlSlotSubmit(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_opt_ WDFREQUEST Request,
    _In_ PVOID MessageBuffer,
    _In_ ULONG MessageSize,
    _In_ CONTROL_SLOT_KIND Kind,
    _In_ ULONG_PTR Information);

/* Synchronous withdrawal, shared by CancelSlot and WDF cancellation. */
NTSTATUS
ControlSlotCancelBatch(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation,
    _In_ const YUMEDISK_CANCEL_SLOT *Cancel);

/* WatchUnitStop: no application request, the completion feeds the disk. The
   create transaction passes the generation it owns; a mismatched row is not
   armed. */
NTSTATUS
ControlSlotSubmitWatch(
    _In_ PCONTROL_SESSION Session,
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

/* Synchronous commands use stack storage and register no completion callback. */
NTSTATUS
ControlSlotSubmitControl(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                         _In_ ULONG Command, _In_ const VOID *Payload, _In_ ULONG Length);

NTSTATUS
ControlSlotForwardControl(_In_ PCONTROL_DISK Disk, _In_ ULONG64 Generation,
                          _In_ const YUMEDISK_MESSAGE *Input);
