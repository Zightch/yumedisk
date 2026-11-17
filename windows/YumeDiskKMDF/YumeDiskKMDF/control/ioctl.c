#include "ioctl.h"
#include <ntstrsafe.h>

#include "..\session\session.h"
#include "..\transport\transport.h"
#include "..\device\friendly_name.h"
#include "media\section.h"

typedef struct _CTRL_INPUT_MESSAGE {
    PUCHAR Buffer;
    size_t BufferSize;
    PYUMEDISK_MESSAGE Message;
    ULONG RequestLength;
} CTRL_INPUT_MESSAGE, *PCTRL_INPUT_MESSAGE;

static
NTSTATUS
ControlGetInputMessage(
    _In_ WDFREQUEST Request,
    _In_ size_t InputBufferLength,
    _Out_ PCTRL_INPUT_MESSAGE InputMessage
)
{
    NTSTATUS status;
    PUCHAR inputBuffer;
    size_t inputSize;
    PYUMEDISK_MESSAGE message;

    RtlZeroMemory(InputMessage, sizeof(*InputMessage));

    if (InputBufferLength < YUMEDISK_MESSAGE_BASE_SIZE) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    inputBuffer = NULL;
    status = WdfRequestRetrieveInputBuffer(Request, InputBufferLength, (PVOID*)&inputBuffer, &inputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    message = (PYUMEDISK_MESSAGE)inputBuffer;
    if (message->Header.PayloadLength > MAXULONG - (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    InputMessage->RequestLength = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE + message->Header.PayloadLength;
    if (message->Header.Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        message->Header.Size > inputSize ||
        message->Header.Size < InputMessage->RequestLength) {
        return STATUS_INVALID_PARAMETER;
    }

    InputMessage->Buffer = inputBuffer;
    InputMessage->BufferSize = inputSize;
    InputMessage->Message = message;
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlGetOutputBuffer(
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t MinimumSize,
    _Outptr_result_bytebuffer_(*OutputSize) PUCHAR* OutputBuffer,
    _Out_ size_t* OutputSize
)
{
    if (OutputBufferLength < MinimumSize) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    return WdfRequestRetrieveOutputBuffer(Request, MinimumSize, (PVOID*)OutputBuffer, OutputSize);
}

static
VOID
ControlInitOutputMessage(
    _Out_writes_bytes_(OutputSize) PUCHAR OutputBuffer,
    _In_ size_t OutputSize,
    _In_ const YUMEDISK_HEADER* Header,
    _In_ ULONG Command,
    _In_ UINT64 SessionId,
    _In_ NTSTATUS Status
)
{
    PYUMEDISK_MESSAGE message;

    if (OutputSize < YUMEDISK_MESSAGE_BASE_SIZE) {
        return;
    }

    message = (PYUMEDISK_MESSAGE)OutputBuffer;
    RtlZeroMemory(OutputBuffer, YUMEDISK_MESSAGE_BASE_SIZE);
    message->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE;
    message->Header.Command = Command;
    message->Header.Status = Status;
    message->Header.Reserved0 = 0u;
    message->Header.SessionId = SessionId;
    if (Header != NULL) {
        message->Header.TxId = Header->TxId;
        message->Header.TargetId = Header->TargetId;
        message->Header.Flags = Header->Flags;
    }
    message->Header.Reserved1 = 0u;
}

static
NTSTATUS
ControlHandleQueryKmdfInfo(
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_KMDF_INFO info;

    if (InputMessage->Message->Header.PayloadLength != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO),
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlZeroMemory(outputBuffer, YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO));
    message = (PYUMEDISK_MESSAGE)outputBuffer;
    ControlInitOutputMessage(
        outputBuffer,
        outputSize,
        &InputMessage->Message->Header,
        YumeDiskCommandQueryKmdfInfo,
        SessionId,
        STATUS_SUCCESS);
    message->Header.PayloadLength = sizeof(YUMEDISK_KMDF_INFO);
    message->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO);

    info = (PYUMEDISK_KMDF_INFO)message->Payload;
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, message->Header.Size);
    return STATUS_SUCCESS;
}

/* Temporary measurement: fold the KMDF side path timings into the debug state
   the miniport returned. Writes nothing when the returned length cannot hold a
   full YUMEDISK_DEBUG_STATE. */
static
VOID
ControlPublishPathProbe(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG BytesReturned
)
{
    PYUMEDISK_DEBUG_STATE debugState;
    PYUMEDISK_PATH_PROBE probe;

    if (Context == NULL ||
        BytesReturned < (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_DEBUG_STATE)) ||
        Message->Header.Size < (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_DEBUG_STATE)) ||
        Message->Header.PayloadLength < (ULONG)sizeof(YUMEDISK_DEBUG_STATE)) {
        return;
    }

    debugState = (PYUMEDISK_DEBUG_STATE)Message->Payload;
    probe = &debugState->PathProbe;
    probe->Samples = (UINT64)InterlockedCompareExchange64(&Context->PathProbe.SlotSamples, 0, 0);
    probe->SubmitQueueTicks = (UINT64)InterlockedCompareExchange64(&Context->PathProbe.SubmitQueueTicks, 0, 0);
    probe->IrpPrepTicks = (UINT64)InterlockedCompareExchange64(&Context->PathProbe.IrpPrepTicks, 0, 0);
    probe->CallDriverTicks = (UINT64)InterlockedCompareExchange64(&Context->PathProbe.CallDriverTicks, 0, 0);
    probe->CompletionTicks = (UINT64)InterlockedCompareExchange64(&Context->PathProbe.CompletionTicks, 0, 0);
}

static
NTSTATUS
ControlProxyMessage(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ PCTRL_INPUT_MESSAGE InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId,
    _Out_opt_ NTSTATUS* CommandStatus
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;
    ULONG bytesReturned;

    outputBuffer = NULL;
    outputSize = 0;
    bytesReturned = 0;

    if (CommandStatus != NULL) {
        *CommandStatus = STATUS_UNSUCCESSFUL;
    }

    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        InputMessage->Message->Header.Size,
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        if (CommandStatus != NULL) {
            *CommandStatus = status;
        }
        return status;
    }

    RtlZeroMemory(outputBuffer, InputMessage->Message->Header.Size);
    RtlCopyMemory(outputBuffer, InputMessage->Buffer, InputMessage->RequestLength);
    ((PYUMEDISK_MESSAGE)outputBuffer)->Header.SessionId = SessionId;

    status = ControlProxyCommand(
        Context,
        outputBuffer,
        InputMessage->RequestLength,
        InputMessage->Message->Header.Size,
        &bytesReturned);
    if (CommandStatus != NULL) {
        *CommandStatus = status;
    }
    if (bytesReturned == 0) {
        bytesReturned = YUMEDISK_MESSAGE_BASE_SIZE;
    }

    if (bytesReturned >= (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        ((PYUMEDISK_MESSAGE)outputBuffer)->Header.SessionId = SessionId;
    }

    if (InputMessage->Message->Header.Command == YumeDiskCommandQueryDebugState) {
        /* Temporary measurement: the miniport filled its fields, KMDF adds its
           own into the same buffer. This has to happen before the request is
           completed, because completion hands the buffer back to the app. */
        ControlPublishPathProbe(
            Context,
            (PYUMEDISK_MESSAGE)outputBuffer,
            bytesReturned);
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
    return STATUS_SUCCESS;
}

static
VOID
ControlHandleHeartbeat(
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;

    outputBuffer = NULL;
    outputSize = 0;

    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        YUMEDISK_MESSAGE_BASE_SIZE,
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    ControlInitOutputMessage(
        outputBuffer,
        outputSize,
        &InputMessage->Message->Header,
        YumeDiskCommandHeartbeat,
        SessionId,
        STATUS_SUCCESS);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, YUMEDISK_MESSAGE_BASE_SIZE);
}

static
NTSTATUS
ControlValidateNotifyDataChangedRequest(
    _In_ const CTRL_INPUT_MESSAGE* InputMessage
)
{
    if (InputMessage->Message->Header.PayloadLength != 0 ||
        InputMessage->Message->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlValidateCreateDiskRequest(
    _In_ const CTRL_INPUT_MESSAGE* InputMessage
)
{
    PYUMEDISK_CREATE_DISK request;

    if (InputMessage->Message->Header.PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) {
        return STATUS_INVALID_PARAMETER;
    }

    request = (PYUMEDISK_CREATE_DISK)InputMessage->Message->Payload;
    if (request->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID ||
        request->FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1u] != L'\0') {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlValidateWriteAckBatchPayload(
    _In_reads_bytes_(PayloadLength) const UCHAR* Payload,
    _In_ ULONG PayloadLength
)
{
    PYUMEDISK_WRITE_ACK_BATCH batch;
    ULONG expectedLength;

    if (PayloadLength < (ULONG)YUMEDISK_WRITE_ACK_BATCH_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    batch = (PYUMEDISK_WRITE_ACK_BATCH)Payload;
    if (batch->RangeCount == 0 ||
        batch->RangeCount >
            ((MAXULONG - (ULONG)YUMEDISK_WRITE_ACK_BATCH_BASE_SIZE) / (ULONG)sizeof(YUMEDISK_WRITE_ACK_RANGE))) {
        return STATUS_INVALID_PARAMETER;
    }

    expectedLength = (ULONG)YUMEDISK_WRITE_ACK_BATCH_SIZE(batch->RangeCount);
    if (PayloadLength != expectedLength) {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlValidateCancelSlotPayload(
    _In_reads_bytes_(PayloadLength) const UCHAR* Payload,
    _In_ ULONG PayloadLength
)
{
    PYUMEDISK_CANCEL_SLOT cancelSlot;

    if (PayloadLength != sizeof(YUMEDISK_CANCEL_SLOT)) {
        return STATUS_INVALID_PARAMETER;
    }

    cancelSlot = (PYUMEDISK_CANCEL_SLOT)Payload;
    if (cancelSlot->SlotId == 0 ||
        cancelSlot->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID ||
        (cancelSlot->SlotType != YumeDiskSlotTypeRead &&
            cancelSlot->SlotType != YumeDiskSlotTypeWrite)) {
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

/* A read batch is the only read slot command: the body carries the acks of the
   previous batch and the slots of the next one. Bounds are checked here rather
   than in the miniport so a malformed batch never reaches the direct endpoint:
   the miniport would have to trust a buffer whose address it cannot validate
   against anything. */
static
ULONG
ControlReadBatchEventBase(
    _In_ const YUMEDISK_READ_BATCH* Batch
)
{
    return YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
        (Batch->SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
}

static
NTSTATUS
ControlValidateReadBatchPayload(
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength
)
{
    PYUMEDISK_READ_BATCH batch;
    PYUMEDISK_READ_BATCH_ACK acks;
    ULONG eventBase;
    ULONG index;

    if (InputMessage->Message->Header.PayloadLength < (ULONG)YUMEDISK_READ_BATCH_BASE_SIZE ||
        InputMessage->Message->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    batch = (PYUMEDISK_READ_BATCH)InputMessage->Message->Payload;
    if (batch->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS ||
        batch->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS ||
        InputMessage->Message->Header.PayloadLength !=
            (ULONG)YUMEDISK_READ_BATCH_SIZE(batch->AckCount) ||
        batch->KernelVa != 0ull ||
        batch->Capacity != 0u ||
        (batch->SlotCount != 0 && InputMessage->Message->Header.TxId == 0)) {
        return STATUS_INVALID_PARAMETER;
    }

    eventBase = ControlReadBatchEventBase(batch);
    if (OutputBufferLength < eventBase) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    acks = (PYUMEDISK_READ_BATCH_ACK)(batch + 1);
    for (index = 0; index < batch->AckCount; ++index) {
        if (acks[index].EventId == 0) {
            return STATUS_INVALID_PARAMETER;
        }

        if (acks[index].DataLength == 0) {
            continue;
        }

        /* An ack that carries its own payload address (media memory the app
           keeps stable for the duration of the call) names no offset into the
           output buffer, so the offset bounds below do not apply to it. */
        if (acks[index].PayloadVa != 0) {
            continue;
        }

        /* The payload area starts after the event array and must stay inside
           the output buffer. Subtraction form: the sum cannot wrap. */
        if (acks[index].PayloadOffset < eventBase ||
            acks[index].PayloadOffset > OutputBufferLength ||
            acks[index].DataLength > OutputBufferLength - acks[index].PayloadOffset) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlHandleReadBatch(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;
    PYUMEDISK_READ_BATCH batch;

    batch = (PYUMEDISK_READ_BATCH)InputMessage->Message->Payload;
    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        ControlReadBatchEventBase(batch),
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return ControlProxyReadBatchAsync(
        Context,
        Request,
        SessionId,
        InputMessage->Message->Header.TxId,
        InputMessage->Message->Header.TargetId,
        outputBuffer,
        outputSize,
        batch);
}

static
NTSTATUS
ControlHandleWriteAckBatch(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;
    ULONG messageSize;
    ULONG copyLength;
    ULONG bytesReturned;

    messageSize = InputMessage->Message->Header.Size;
    if (messageSize < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        messageSize < InputMessage->RequestLength) {
        return STATUS_INVALID_PARAMETER;
    }

    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(Request, OutputBufferLength, messageSize, &outputBuffer, &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    copyLength = InputMessage->RequestLength;
    if (copyLength > messageSize) {
        copyLength = messageSize;
    }

    RtlZeroMemory(outputBuffer, messageSize);
    RtlCopyMemory(outputBuffer, InputMessage->Buffer, copyLength);
    ((PYUMEDISK_MESSAGE)outputBuffer)->Header.SessionId = SessionId;

    bytesReturned = 0;
    status = ControlSubmitSyncMessage(
        Context,
        (PYUMEDISK_MESSAGE)outputBuffer,
        messageSize,
        &bytesReturned);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (bytesReturned < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        bytesReturned = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, bytesReturned);
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlHandlePostWriteSlot(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;

    if (InputMessage->Message->Header.PayloadLength != 0 ||
        InputMessage->Message->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE,
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return ControlProxySubmitSlotAsync(
        Context,
        Request,
        SessionId,
        InputMessage->Message->Header.TxId,
        InputMessage->Message->Header.TargetId,
        YumeDiskSlotTypeWrite,
        outputBuffer,
        outputSize);
}

static
NTSTATUS
ControlValidateWriteBatchPayload(
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength
)
{
    PYUMEDISK_WRITE_BATCH batch;
    UINT64 required;

    if (InputMessage->Message->Header.PayloadLength < (ULONG)YUMEDISK_WRITE_BATCH_BASE_SIZE ||
        InputMessage->Message->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    batch = (PYUMEDISK_WRITE_BATCH)InputMessage->Message->Payload;
    if (batch->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS ||
        batch->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS ||
        batch->KernelVa != 0ull ||
        batch->Capacity != 0u ||
        InputMessage->Message->Header.PayloadLength !=
            (ULONG)YUMEDISK_WRITE_BATCH_REQUEST_SIZE(batch->AckCount) ||
        (batch->SlotCount != 0 &&
         (batch->SlotCapacity < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE ||
          InputMessage->Message->Header.TxId == 0))) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Subtraction form: the sum cannot wrap past what the app may post. */
    required = YUMEDISK_WRITE_BATCH_SIZE(batch->SlotCount, batch->SlotCapacity);
    if (required > (UINT64)OutputBufferLength) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlHandleWriteBatch(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;
    PYUMEDISK_WRITE_BATCH batch;
    size_t required;

    batch = (PYUMEDISK_WRITE_BATCH)InputMessage->Message->Payload;
    required = (size_t)YUMEDISK_WRITE_BATCH_SIZE(batch->SlotCount, batch->SlotCapacity);

    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(Request, OutputBufferLength, required, &outputBuffer, &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return ControlProxyWriteBatchAsync(
        Context,
        Request,
        SessionId,
        InputMessage->Message->Header.TxId,
        InputMessage->Message->Header.TargetId,
        outputBuffer,
        outputSize,
        batch,
        InputMessage->Message->Header.PayloadLength);
}

static
NTSTATUS
ControlHandlePostEventSlot(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ const CTRL_INPUT_MESSAGE* InputMessage,
    _In_ size_t OutputBufferLength,
    _In_ UINT64 SessionId
)
{
    NTSTATUS status;
    PUCHAR outputBuffer;
    size_t outputSize;

    if (InputMessage->Message->Header.PayloadLength != 0 ||
        InputMessage->Message->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    outputBuffer = NULL;
    outputSize = 0;
    status = ControlGetOutputBuffer(
        Request,
        OutputBufferLength,
        sizeof(YUMEDISK_DISK_EVENT),
        &outputBuffer,
        &outputSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return ControlProxySubmitEventSlotAsync(
        Context,
        Request,
        SessionId,
        InputMessage->Message->Header.TxId,
        InputMessage->Message->Header.TargetId,
        outputBuffer,
        outputSize);
}

/* E2 实验：把 IoRequestDeviceEject 发起后观察到的 target device change
   通知回给调用者。验证完成后整段删除。 */
typedef struct _YUM_TEST_EJECT_CONTEXT {
    KEVENT Event;
    volatile LONG EventKind;
    volatile LONG LastStatus;
} YUM_TEST_EJECT_CONTEXT, *PYUM_TEST_EJECT_CONTEXT;

static const GUID YumTargetDeviceQueryRemoveGuid = {
    0xcb3a4006L, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
};
static const GUID YumTargetDeviceRemoveCancelledGuid = {
    0xcb3a4007L, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
};
static const GUID YumTargetDeviceRemoveCompleteGuid = {
    0xcb3a4008L, 0x46f0, 0x11d0, { 0xb0, 0x8f, 0x00, 0x60, 0x97, 0x13, 0x05, 0x3f }
};

static
NTSTATUS
ControlTestEjectNotification(
    _In_ PVOID NotificationStructure,
    _In_ PVOID Context
)
{
    PTARGET_DEVICE_CUSTOM_NOTIFICATION notification;
    PYUM_TEST_EJECT_CONTEXT context;
    LONG kind;

    notification = (PTARGET_DEVICE_CUSTOM_NOTIFICATION)NotificationStructure;
    context = (PYUM_TEST_EJECT_CONTEXT)Context;
    if (notification == NULL || context == NULL) {
        return STATUS_SUCCESS;
    }

    kind = 0;
    if (IsEqualGUID(&notification->Event, &YumTargetDeviceQueryRemoveGuid)) {
        kind = 1;
    } else if (IsEqualGUID(&notification->Event, &YumTargetDeviceRemoveCompleteGuid)) {
        kind = 2;
    } else if (IsEqualGUID(&notification->Event, &YumTargetDeviceRemoveCancelledGuid)) {
        kind = 3;
    }
    if (kind == 0) {
        return STATUS_SUCCESS;
    }

    InterlockedExchange(&context->EventKind, kind);
    KeSetEvent(&context->Event, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

static
VOID
ControlHandleTestEject(
    _In_ WDFREQUEST Request,
    _In_ size_t InputBufferLength,
    _In_ size_t OutputBufferLength
)
{
    NTSTATUS status;
    PYUMEDISK_TEST_EJECT_REQUEST input;
    PYUMEDISK_TEST_EJECT_RESULT output;
    size_t length;
    WCHAR nameBuffer[64];
    UNICODE_STRING deviceName;
    PFILE_OBJECT fileObject;
    PDEVICE_OBJECT deviceObject;
    PVOID notificationEntry;
    YUM_TEST_EJECT_CONTEXT context;
    LARGE_INTEGER frequency;
    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LARGE_INTEGER timeout;
    ULONG timeoutMs;

    UNREFERENCED_PARAMETER(InputBufferLength);
    UNREFERENCED_PARAMETER(OutputBufferLength);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*input), (PVOID*)&input, &length);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*output), (PVOID*)&output, &length);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    RtlZeroMemory(output, sizeof(*output));
    timeoutMs = input->TimeoutMs != 0 ? input->TimeoutMs : 10000;

    status = RtlStringCchPrintfW(
        nameBuffer,
        RTL_NUMBER_OF(nameBuffer),
        L"\\Device\\Harddisk%lu\\DR0",
        (unsigned long)input->DiskNumber);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    RtlInitUnicodeString(&deviceName, nameBuffer);

    fileObject = NULL;
    deviceObject = NULL;
    status = IoGetDeviceObjectPointer(
        &deviceName,
        FILE_READ_ATTRIBUTES,
        &fileObject,
        &deviceObject);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    KeInitializeEvent(&context.Event, NotificationEvent, FALSE);
    context.EventKind = 0;
    context.LastStatus = 0;
    notificationEntry = NULL;
    status = IoRegisterPlugPlayNotification(
        EventCategoryTargetDeviceChange,
        0,
        deviceObject,
        WdfDriverWdmGetDriverObject(WdfGetDriver()),
        ControlTestEjectNotification,
        &context,
        &notificationEntry);
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(fileObject);
        WdfRequestComplete(Request, status);
        return;
    }

    start = KeQueryPerformanceCounter(&frequency);
    IoRequestDeviceEject(deviceObject);
    timeout.QuadPart = -(LONGLONG)timeoutMs * 10000;
    (void)KeWaitForSingleObject(&context.Event, Executive, KernelMode, FALSE, &timeout);
    end = KeQueryPerformanceCounter(NULL);

    (void)IoUnregisterPlugPlayNotification(notificationEntry);
    ObDereferenceObject(fileObject);

    output->EventKind = (ULONG)context.EventKind;
    output->LastStatus = context.LastStatus;
    if (frequency.QuadPart != 0) {
        output->ElapsedMs = (ULONG)(
            ((end.QuadPart - start.QuadPart) * 1000) / frequency.QuadPart);
    }
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*output));
}

VOID
ControlEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode
)
{
    WDFFILEOBJECT fileObject;
    PCTRL_FILE_CONTEXT sessionContext;
    CTRL_INPUT_MESSAGE inputMessage;
    UINT64 sessionId;
    NTSTATUS status;
    ULONG command;

    UNREFERENCED_PARAMETER(Queue);

    if (IoControlCode == IOCTL_YUMEDISK_TEST_EJECT) {
        ControlHandleTestEject(Request, InputBufferLength, OutputBufferLength);
        return;
    }

    if (IoControlCode != IOCTL_YUMEDISK_APP_COMMAND) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    status = ControlGetInputMessage(Request, InputBufferLength, &inputMessage);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    fileObject = WdfRequestGetFileObject(Request);
    if (fileObject == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    command = inputMessage.Message->Header.Command;

    if (command == YumeDiskCommandHeartbeat) {
        status = ControlSessionHeartbeat(fileObject, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        ControlHandleHeartbeat(Request, &inputMessage, OutputBufferLength, sessionId);
        return;
    }

    if (command == YumeDiskCommandReadBatch) {
        sessionContext = NULL;
        status = ControlSessionAcquireSlot(fileObject, &sessionContext, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlValidateReadBatchPayload(&inputMessage, OutputBufferLength);
        if (!NT_SUCCESS(status)) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlHandleReadBatch(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId);
        if (!NT_SUCCESS(status) && status != STATUS_PENDING) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
        }
        return;
    }

    if (command == YumeDiskCommandWriteAckBatch) {
        sessionContext = NULL;
        status = ControlSessionAcquire(fileObject, &sessionContext, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlValidateWriteAckBatchPayload(
            inputMessage.Message->Payload,
            inputMessage.Message->Header.PayloadLength);
        if (!NT_SUCCESS(status)) {
            ControlSessionRelease(sessionContext);
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlHandleWriteAckBatch(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId);
        ControlSessionRelease(sessionContext);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
        }
        return;
    }

    if (command == YumeDiskCommandPostWriteSlot) {
        sessionContext = NULL;
        status = ControlSessionAcquireSlot(fileObject, &sessionContext, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlHandlePostWriteSlot(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId);
        if (!NT_SUCCESS(status) && status != STATUS_PENDING) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
        }
        return;
    }

    if (command == YumeDiskCommandWriteBatch) {
        sessionContext = NULL;
        status = ControlSessionAcquireSlot(fileObject, &sessionContext, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlValidateWriteBatchPayload(&inputMessage, OutputBufferLength);
        if (!NT_SUCCESS(status)) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlHandleWriteBatch(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId);
        if (!NT_SUCCESS(status) && status != STATUS_PENDING) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
        }
        return;
    }

    if (command == YumeDiskCommandPostEventSlot) {
        sessionContext = NULL;
        status = ControlSessionAcquireSlot(fileObject, &sessionContext, &sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlHandlePostEventSlot(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId);
        if (!NT_SUCCESS(status) && status != STATUS_PENDING) {
            ControlSessionReleaseSlot(sessionContext);
            WdfRequestComplete(Request, status);
        }
        return;
    }

    sessionContext = NULL;
    status = ControlSessionAcquire(fileObject, &sessionContext, &sessionId);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    switch (command) {
    case YumeDiskCommandQueryKmdfInfo:
        status = ControlHandleQueryKmdfInfo(Request, &inputMessage, OutputBufferLength, sessionId);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
        }
        ControlSessionRelease(sessionContext);
        return;
    case YumeDiskCommandQueryScsiInfo:
    case YumeDiskCommandQueryDebugState:
    case YumeDiskCommandCreateDisk:
    case YumeDiskCommandNotifyDataChanged:
    case YumeDiskCommandRemoveDisk:
    case YumeDiskCommandRemoveAllDisks:
    {
        PCTRL_DEVICE_CONTEXT deviceContext;
        PVOID mediaSection;
        NTSTATUS commandStatus;

        deviceContext = ControlGetContext(WdfFileObjectGetDevice(fileObject));
        commandStatus = STATUS_UNSUCCESSFUL;
        mediaSection = NULL;
        if (command == YumeDiskCommandCreateDisk) {
            status = ControlValidateCreateDiskRequest(&inputMessage);
            if (!NT_SUCCESS(status)) {
                ControlSessionRelease(sessionContext);
                WdfRequestComplete(Request, status);
                return;
            }

            status = ControlMediaSectionPrepare(
                (PYUMEDISK_CREATE_DISK)inputMessage.Message->Payload,
                &mediaSection);
            if (!NT_SUCCESS(status)) {
                ControlSessionRelease(sessionContext);
                WdfRequestComplete(Request, status);
                return;
            }

            ControlFriendlyNamePrepare(
                deviceContext,
                (PYUMEDISK_CREATE_DISK)inputMessage.Message->Payload);
        } else if (command == YumeDiskCommandNotifyDataChanged) {
            status = ControlValidateNotifyDataChangedRequest(&inputMessage);
            if (!NT_SUCCESS(status)) {
                ControlSessionRelease(sessionContext);
                WdfRequestComplete(Request, status);
                return;
            }
        }

        if (command == YumeDiskCommandRemoveDisk) {
            ControlFriendlyNameCancelTarget(
                deviceContext,
                inputMessage.Message->Header.TargetId);
        } else if (command == YumeDiskCommandRemoveAllDisks) {
            ControlFriendlyNameCancelAll(
                deviceContext);
        }

        status = ControlProxyMessage(
            sessionContext,
            Request,
            &inputMessage,
            OutputBufferLength,
            sessionId,
            &commandStatus);
        if (command == YumeDiskCommandCreateDisk) {
            /* The create call is synchronous: the miniport has mapped the view
               by now, and the view keeps the section alive after this
               reference is dropped. */
            ControlMediaSectionRelease(mediaSection);
        }
        if (command == YumeDiskCommandCreateDisk && !NT_SUCCESS(commandStatus)) {
            ControlFriendlyNameCancelTarget(
                deviceContext,
                inputMessage.Message->Header.TargetId);
        }
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
        }
        ControlSessionRelease(sessionContext);
        return;
    }
    case YumeDiskCommandCancelSlot:
        status = ControlValidateCancelSlotPayload(
            inputMessage.Message->Payload,
            inputMessage.Message->Header.PayloadLength);
        if (!NT_SUCCESS(status)) {
            ControlSessionRelease(sessionContext);
            WdfRequestComplete(Request, status);
            return;
        }

        status = ControlProxyMessage(sessionContext, Request, &inputMessage, OutputBufferLength, sessionId, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
        }
        ControlSessionRelease(sessionContext);
        return;
    default:
        ControlSessionRelease(sessionContext);
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}
