#pragma once

#include "../core/defs.h"

/*
 * One storport miniport instance per child adapter. The adapter's storport
 * device object arrives in the child's own start report; the bus never
 * enumerates or polls storport interfaces.
 *
 * The row's device object reference is dropped by ControlMiniportClose. No
 * file object is ever held: an open file object would veto an external PnP
 * removal of the adapter.
 */
VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk);

NTSTATUS
ControlMiniportAttach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId,
    _In_ ULONG64 Generation);

NTSTATUS
ControlMiniportDetach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId);

/*
 * Synchronous miniport command. Buffer is [SRB_IO_CONTROL][YUMEDISK_MESSAGE]
 * with MessageSize bytes of message behind the control header. The wait has
 * no deadline: the port driver completes the request and the SRB Timeout is
 * the platform's own budget, not a liveness check.
 */
NTSTATUS
ControlMiniportSend(
    _In_ PCONTROL_DISK Disk,
    _Inout_ PVOID Buffer,
    _In_ ULONG MessageSize);

/* Send and require both the transport and the message header to succeed. */
NTSTATUS
ControlMiniportCall(
    _In_ PCONTROL_DISK Disk,
    _Inout_ PVOID Buffer,
    _In_ ULONG MessageSize);
