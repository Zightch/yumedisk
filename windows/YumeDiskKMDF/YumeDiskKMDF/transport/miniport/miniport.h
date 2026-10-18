#pragma once

#include "..\..\core\defs.h"

NTSTATUS
ControlOpenMiniportHandle(
    _Out_ HANDLE* Handle,
    _Out_opt_ PFILE_OBJECT* FileObject,
    _Out_opt_ PDEVICE_OBJECT* DeviceObject
);

NTSTATUS
ControlAttachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

VOID
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

NTSTATUS
ControlProxyCommand(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
);

/* Synchronous direct call: the miniport runs the command on this thread and
   never defers it, so the caller gets the finished message back before this
   returns. Used by commands that do not own a slot (write acks). */
NTSTATUS
ControlSubmitSyncMessage(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _Out_ ULONG* BytesReturned
);

VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

VOID
ControlSendSessionCleanup(
    _In_ PCTRL_FILE_CONTEXT Context
);
