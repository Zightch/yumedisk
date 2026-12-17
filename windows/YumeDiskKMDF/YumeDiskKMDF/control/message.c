/*++
    control/message.c - message buffers, envelope checks and application
    buffer mappings.

    A forwarding buffer is one YUMEDISK_MESSAGE. The miniport answers with its
    return status, so the same buffer is handed to it and read back.
--*/

#include "../core/memory.h"
#include "../session/session.h"
#include "message.h"

#define CONTROL_TAG_MESSAGE 'MMYD'

PVOID
ControlMessageAllocate(
    _In_ ULONG MessageSize)
{
    return ControlAllocate(MessageSize, CONTROL_TAG_MESSAGE);
}

VOID
ControlMessageFree(
    _In_ PVOID Buffer)
{
    ControlFree(Buffer);
}

PYUMEDISK_MESSAGE
ControlMessageAt(
    _In_ PVOID Buffer)
{
    return (PYUMEDISK_MESSAGE)Buffer;
}

VOID
ControlMessageInit(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _In_ ULONG Command,
    _In_ ULONGLONG SessionId,
    _In_ ULONG DiskHandle,
    _In_ ULONG PayloadLength)
{
    Message->Header.Size = MessageSize;
    Message->Header.Command = Command;
    Message->Header.Status = STATUS_SUCCESS;
    Message->Header.Reserved0 = 0;
    Message->Header.SessionId = SessionId;
    Message->Header.TxId = 0;
    Message->Header.DiskHandle = DiskHandle;
    Message->Header.Flags = 0;
    Message->Header.PayloadLength = PayloadLength;
    Message->Header.Reserved1 = 0;
}

VOID
ControlMessagePrepareShort(
    _In_ PCONTROL_SESSION Session,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output,
    _In_ BOOLEAN EchoDiskHandle)
{
    PYUMEDISK_MESSAGE response = (PYUMEDISK_MESSAGE)Output;

    ControlMessageInit(response, (ULONG)YUMEDISK_MESSAGE_BASE_SIZE, Input->Header.Command,
                       ControlSessionGetId(Session), EchoDiskHandle ? Input->Header.DiskHandle : 0, 0);
    response->Header.TxId = Input->Header.TxId;
    response->Header.Flags = Input->Header.Flags;
}

VOID
ControlMessageFinishShort(_In_ WDFREQUEST Request, _In_ PVOID Output, _In_ NTSTATUS Status)
{
    ((PYUMEDISK_MESSAGE)Output)->Header.Status = Status;
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE);
}

VOID
ControlMessageCompleteShort(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output,
    _In_ BOOLEAN EchoDiskHandle,
    _In_ NTSTATUS Status)
{
    ControlMessagePrepareShort(Session, Input, Output, EchoDiskHandle);
    ControlMessageFinishShort(Request, Output, Status);
}

NTSTATUS
ControlMessageValidateEnvelope(
    _In_ const YUMEDISK_HEADER *Header,
    _In_ ULONG InputLength,
    _Out_ PULONG PayloadLength)
{
    *PayloadLength = 0;

    if (Header->Size != InputLength || InputLength < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        Header->PayloadLength != InputLength - (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        Header->Status || Header->Flags || Header->Reserved0 || Header->Reserved1) {
        return STATUS_INVALID_PARAMETER;
    }

    *PayloadLength = Header->PayloadLength;
    return STATUS_SUCCESS;
}

NTSTATUS
ControlMessageRetrieveOutputMapping(
    _In_ WDFREQUEST Request,
    _Out_ PVOID *SystemAddress,
    _Out_ PULONG Capacity)
{
    PMDL mdl = NULL;
    NTSTATUS status;

    *SystemAddress = NULL;
    *Capacity = 0;

    status = WdfRequestRetrieveOutputWdmMdl(Request, &mdl);
    if (!NT_SUCCESS(status) || (mdl == NULL)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    *Capacity = MmGetMdlByteCount(mdl);
    *SystemAddress = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority);
    if (*SystemAddress == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return STATUS_SUCCESS;
}
