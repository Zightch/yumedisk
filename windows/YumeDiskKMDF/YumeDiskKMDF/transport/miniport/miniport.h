#pragma once

#include "../../core/defs.h"

/*
 * Direct control endpoint: AttachControl hands the miniport the completion
 * routine and gets the submit routine back; every slot command is then called
 * on the submitter's thread. The completion routine is device-wide, so the
 * submitter names each submission with a slot object it owns until the
 * command settles.
 */
NTSTATUS
ControlMiniportOpen(
    _In_ PCTRL_SESSION Session);

VOID
ControlMiniportClose(
    _In_ PCTRL_SESSION Session);

NTSTATUS
ControlMiniportAttach(
    _In_ PCTRL_SESSION Session);

NTSTATUS
ControlMiniportDetach(
    _In_ PCTRL_SESSION Session);

BOOLEAN
ControlMiniportGetEndpoint(
    _In_ PCTRL_SESSION Session,
    _Out_ PULONG64 SubmitRoutine,
    _Out_ PULONG64 MiniportContext);

/*
 * Synchronous miniport command. Buffer is [SRB_IO_CONTROL][YUMEDISK_MESSAGE]
 * with MessageSize bytes of message behind the 28-byte header. The driver
 * waits for its own request to complete with no deadline; the platform
 * Timeout in the SRB is the only budget and it is not a liveness check.
 */
NTSTATUS
ControlMiniportSend(
    _In_ PCTRL_SESSION Session,
    _In_ PVOID Buffer,
    _In_ ULONG MessageSize);

PVOID
ControlMiniportAllocateMessage(
    _In_ ULONG MessageSize);

VOID
ControlMiniportFreeMessage(
    _In_ PVOID Buffer);
