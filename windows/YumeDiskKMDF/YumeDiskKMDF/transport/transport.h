#pragma once

#include "..\core\defs.h"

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

NTSTATUS
ControlProxySubmitSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ UINT32 SlotType,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
);

NTSTATUS
ControlProxyReadAckSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize,
    _In_ const YUMEDISK_READ_ACK_SLOT* ReadAckSlot
);

NTSTATUS
ControlProxySubmitEventSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
);

VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
);

VOID
ControlSendSessionCleanup(
    _In_ PCTRL_FILE_CONTEXT Context
);
