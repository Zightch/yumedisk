#pragma once

#include "../core/defs.h"

/*
 * One storport miniport instance per child adapter. The KMDF never owns a
 * global adapter: it finds the interface whose physical device object is the
 * child PDO it just reported, and handshakes with that adapter alone.
 *
 * The returned device object carries one reference. No file object is kept:
 * an open file object would veto an external PnP removal of the adapter.
 */
NTSTATUS
ControlMiniportOpenForPdo(
    _In_ PDEVICE_OBJECT ChildPdo,
    _Out_ PDEVICE_OBJECT *DeviceObject);

VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk);

NTSTATUS
ControlMiniportAttach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId);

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
