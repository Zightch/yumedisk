#pragma once

#include "../core/defs.h"

PVOID
ControlMessageAllocate(
    _In_ ULONG MessageSize);

VOID
ControlMessageFree(
    _In_ PVOID Buffer);

PYUMEDISK_MESSAGE
ControlMessageAt(
    _In_ PVOID Buffer);

VOID
ControlMessageInit(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ ULONG Command,
    _In_ ULONGLONG SessionId,
    _In_ ULONG DiskHandle,
    _In_ ULONG PayloadLength);

NTSTATUS
ControlMessageValidateEnvelope(
    _In_ const YUMEDISK_HEADER *Header,
    _In_ ULONG InputLength,
    _Out_ PULONG PayloadLength);

/*
 * Map the application's output buffer (METHOD_OUT_DIRECT) into system space.
 * The returned address is only dereferenced on the submitting thread.
 */
NTSTATUS
ControlMessageRetrieveOutputMapping(
    _In_ WDFREQUEST Request,
    _Out_ PVOID *SystemAddress,
    _Out_ PULONG Capacity);
