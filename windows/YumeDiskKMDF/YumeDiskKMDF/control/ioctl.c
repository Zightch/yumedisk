/*++
    control/ioctl.c - IOCTL_YUMEDISK_APP_COMMAND dispatch.

    Envelope checks (message length, Header.Size, payload bounds) run for
    every command before it is dispatched. Each command then applies its own
    field rules, forwards through the synchronous miniport path or the direct
    endpoint, and completes the request only after the miniport has stopped
    writing the output buffer.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../device/device.h"
#include "../device/friendly_name.h"
#include "../session/session.h"
#include "../transport/miniport/miniport.h"
#include "../transport/runtime.h"
#include "../transport/slot/slot.h"
#include "media/section.h"
#include "ioctl.h"

#include <ntddscsi.h>
#include <ntstrsafe.h>

/* ---- 临时诊断：控制命令落地（排查结束后删除） ---- */
#define CTRL_TRACE 0

static HANDLE CtrlLogHandle;

VOID
CtlTrace(
    _In_z_ const char *Tag,
    _In_ ULONG A,
    _In_ ULONG B)
{
    char line[96];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK iosb;
    ULONG length = 0;

    /* 0 时整段被优化掉：每条命令/每次投批都同步写文件会把吞吐和 C 盘 I/O
       完全带偏，测吞吐时必须关掉。 */
    if (!CTRL_TRACE) {
        return;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    if (CtrlLogHandle == NULL) {
        RtlInitUnicodeString(&path, L"\\??\\C:\\yumekmdf.log");
        InitializeObjectAttributes(&attributes,
                                   &path,
                                   OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
                                   NULL,
                                   NULL);
        if (!NT_SUCCESS(ZwCreateFile(&CtrlLogHandle,
                                     FILE_APPEND_DATA | SYNCHRONIZE,
                                     &attributes,
                                     &iosb,
                                     NULL,
                                     FILE_ATTRIBUTE_NORMAL,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     FILE_OPEN_IF,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_WRITE_THROUGH,
                                     NULL,
                                     0))) {
            return;
        }
    }

    if (!NT_SUCCESS(RtlStringCchPrintfA(line,
                                        sizeof(line),
                                        "%-10s a=%08x b=%08x\r\n",
                                        Tag,
                                        A,
                                        B))) {
        return;
    }

    while ((length < sizeof(line)) && (line[length] != '\0')) {
        length++;
    }

    (VOID)ZwWriteFile(CtrlLogHandle, NULL, NULL, NULL, &iosb,
                      line, length, NULL, NULL);
}

typedef enum _CTRL_NAME_ACTION {
    ControlNameNone = 0,
    ControlNameTarget,
    ControlNameAll
} CTRL_NAME_ACTION;

static
NTSTATUS
ControlValidateEnvelope(
    _In_ const YUMEDISK_HEADER *Header,
    _In_ ULONG InputLength,
    _Out_ PULONG PayloadLength)
{
    *PayloadLength = 0;

    if (Header->PayloadLength >
        (MAXULONG - (ULONG)YUMEDISK_MESSAGE_BASE_SIZE)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Header->Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Header->Size > InputLength) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Header->Size <
        ((ULONG)YUMEDISK_MESSAGE_BASE_SIZE + Header->PayloadLength)) {
        return STATUS_INVALID_PARAMETER;
    }

    *PayloadLength = Header->PayloadLength;
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlForwardBuild(
    _In_ PCTRL_SESSION Session,
    _In_ const YUMEDISK_HEADER *Header,
    _In_ const UCHAR *Payload,
    _Out_ PVOID *Buffer)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;

    buffer = ControlMiniportAllocateMessage(Header->Size);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header = *Header;
    message->Header.Status = 0;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;
    message->Header.SessionId = ControlSessionGetId(Session);

    if (Header->PayloadLength != 0) {
        RtlCopyMemory(message->Payload, Payload, Header->PayloadLength);
    }

    *Buffer = buffer;
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlRetrieveForwardOutput(
    _In_ WDFREQUEST Request,
    _In_ ULONG MessageSize,
    _Out_ PVOID *Output,
    _Out_ size_t *OutputLength)
{
    NTSTATUS status;

    status = WdfRequestRetrieveOutputBuffer(Request,
                                            MessageSize,
                                            Output,
                                            OutputLength);
    if (!NT_SUCCESS(status)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlForwardExecute(
    _In_ PCTRL_SESSION Session,
    _In_ PVOID Buffer,
    _In_ ULONG MessageSize,
    _In_ PVOID Output,
    _In_ size_t OutputLength,
    _Out_ PBOOLEAN ResponseValid,
    _Out_ PULONG ResponseLength)
{
    PSRB_IO_CONTROL control;
    PYUMEDISK_MESSAGE message;
    NTSTATUS status;

    *ResponseValid = FALSE;
    *ResponseLength = 0;

    status = ControlMiniportSend(Session, Buffer, MessageSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    control = (PSRB_IO_CONTROL)Buffer;
    message = (PYUMEDISK_MESSAGE)((PUCHAR)Buffer + CONTROL_IOCTL_HEADER_SIZE);

    if ((control->Length < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) ||
        (control->Length > MessageSize) ||
        ((size_t)control->Length > OutputLength)) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /* The session id is the proxy's, never the value the application
       happened to leave in the request. */
    message->Header.SessionId = ControlSessionGetId(Session);

    RtlCopyMemory(Output, message, control->Length);

    *ResponseValid = TRUE;
    *ResponseLength = control->Length;
    return (NTSTATUS)control->ReturnCode;
}

/*
 * Send one validated message through the synchronous miniport path.
 * The name action, when present, runs only after admission, so a request
 * rejected by the closing gate has no side effect.
 */
static
VOID
ControlForwardValidated(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ CTRL_NAME_ACTION NameAction,
    _In_ ULONG NameTarget)
{
    PCTRL_DEVICE device;
    PVOID buffer = NULL;
    PVOID output = NULL;
    size_t outputLength = 0;
    BOOLEAN responseValid = FALSE;
    ULONG responseLength = 0;
    NTSTATUS status;

    status = ControlRetrieveForwardOutput(Request,
                                          Input->Header.Size,
                                          &output,
                                          &outputLength);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlForwardBuild(Session,
                                 &Input->Header,
                                 Input->Payload,
                                 &buffer);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        ControlMiniportFreeMessage(buffer);
        WdfRequestComplete(Request, status);
        return;
    }

    device = ControlGetDeviceContext(Session->Device);

    switch (NameAction) {
    case ControlNameTarget:
        ControlFriendlyNameCancel(device, NameTarget);
        break;
    case ControlNameAll:
        ControlFriendlyNameCancelAll(device);
        break;
    case ControlNameNone:
    default:
        break;
    }

    status = ControlForwardExecute(Session,
                                   buffer,
                                   Input->Header.Size,
                                   output,
                                   outputLength,
                                   &responseValid,
                                   &responseLength);

    ControlMiniportFreeMessage(buffer);
    ControlRuntimeReleaseInFlight(&Session->Runtime);

    if (responseValid) {
        WdfRequestCompleteWithInformation(Request, status, responseLength);
    } else {
        WdfRequestComplete(Request, status);
    }
}

static
VOID
ControlHandleQueryKmdfInfo(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_MESSAGE response;
    PYUMEDISK_KMDF_INFO info;
    PVOID output;
    size_t outputLength;
    NTSTATUS status;
    CTRL_SESSION_STATE state;

    if (Input->Header.PayloadLength != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    state = ControlSessionGetState(Session);
    if (state != ControlSessionActive) {
        WdfRequestComplete(Request, ControlSessionStateStatus(state));
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, 52, &output, &outputLength);
    if (!NT_SUCCESS(status) || (outputLength < 52)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    response = (PYUMEDISK_MESSAGE)output;
    RtlZeroMemory(response, 52);
    response->Header.Size = 52;
    response->Header.Command = YumeDiskCommandQueryKmdfInfo;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.TargetId = Input->Header.TargetId;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = sizeof(YUMEDISK_KMDF_INFO);

    info = (PYUMEDISK_KMDF_INFO)response->Payload;
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 52);
}

static
VOID
ControlHandleHeartbeat(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_MESSAGE response;
    PVOID output;
    size_t outputLength;
    NTSTATUS status;

    if (ControlSessionGetState(Session) != ControlSessionActive) {
        WdfRequestComplete(Request,
                           ControlSessionStateStatus(
                               ControlSessionGetState(Session)));
        return;
    }
    if ((ControlSessionGetId(Session) == 0) ||
        (Session->Runtime.MiniportFileObject == NULL)) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, 48, &output, &outputLength);
    if (!NT_SUCCESS(status) || (outputLength < 48)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    ControlSessionHeartbeat(Session);

    response = (PYUMEDISK_MESSAGE)output;
    RtlZeroMemory(response, 48);
    response->Header.Size = 48;
    response->Header.Command = YumeDiskCommandHeartbeat;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.TargetId = Input->Header.TargetId;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = 0;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 48);
}

static
VOID
ControlHandleCreateDisk(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_CREATE_DISK create;
    PYUMEDISK_MESSAGE message;
    PCTRL_DEVICE device;
    PVOID section = NULL;
    PVOID buffer = NULL;
    PVOID output = NULL;
    size_t outputLength = 0;
    BOOLEAN responseValid = FALSE;
    ULONG responseLength = 0;
    NTSTATUS status;

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_CREATE_DISK)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    create = (PYUMEDISK_CREATE_DISK)Input->Payload;

    if ((Input->Header.TargetId != create->TargetId) ||
        (Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) ||
        (create->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (create->FriendlyName[YUMEDISK_FRIENDLY_NAME_MAX_CHARS - 1] != L'\0') {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlMediaSectionReference(create->MediaSection, &section);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlRetrieveForwardOutput(Request,
                                          Input->Header.Size,
                                          &output,
                                          &outputLength);
    if (!NT_SUCCESS(status)) {
        ControlMediaSectionRelease(section);
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlForwardBuild(Session,
                                 &Input->Header,
                                 Input->Payload,
                                 &buffer);
    if (!NT_SUCCESS(status)) {
        ControlMediaSectionRelease(section);
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        ControlMiniportFreeMessage(buffer);
        ControlMediaSectionRelease(section);
        WdfRequestComplete(Request, status);
        return;
    }

    device = ControlGetDeviceContext(Session->Device);
    ControlFriendlyNamePrepare(device, create->TargetId, create->FriendlyName);

    /* The application's section handle becomes the referenced object. */
    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    ((PYUMEDISK_CREATE_DISK)message->Payload)->MediaSection =
        (ULONG64)(ULONG_PTR)section;

    status = ControlForwardExecute(Session,
                                   buffer,
                                   Input->Header.Size,
                                   output,
                                   outputLength,
                                   &responseValid,
                                   &responseLength);

    if (!responseValid || (status != STATUS_SUCCESS)) {
        ControlFriendlyNameCancel(device, create->TargetId);
    }

    ControlMiniportFreeMessage(buffer);
    ControlMediaSectionRelease(section);
    ControlRuntimeReleaseInFlight(&Session->Runtime);

    if (responseValid) {
        WdfRequestCompleteWithInformation(Request, status, responseLength);
    } else {
        WdfRequestComplete(Request, status);
    }
}

static
NTSTATUS
ControlRetrieveOutputMapping(
    _In_ WDFREQUEST Request,
    _Out_ PVOID *SystemAddress,
    _Out_ PULONG Capacity)
{
    PMDL mdl = NULL;
    NTSTATUS status;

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

static
VOID
ControlHandlePostEventSlot(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_EVENT_SLOT_DESCRIPTOR slot;
    NTSTATUS status;

    if (Input->Header.PayloadLength != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (Input->Header.TxId == 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlRetrieveOutputMapping(Request, &systemAddress, &capacity);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    if (capacity < sizeof(YUMEDISK_DISK_EVENT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    buffer = ControlMiniportAllocateMessage(88);
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header.Size = 88;
    message->Header.Command = YumeDiskCommandSubmitEventSlot;
    message->Header.SessionId = ControlSessionGetId(Session);
    message->Header.TargetId = Input->Header.TargetId;
    message->Header.PayloadLength = sizeof(YUMEDISK_SUBMIT_EVENT_SLOT);

    slot = &((PYUMEDISK_SUBMIT_EVENT_SLOT)message->Payload)->Slot;
    slot->SessionId = ControlSessionGetId(Session);
    slot->SlotId = Input->Header.TxId;
    slot->TargetId = Input->Header.TargetId;
    slot->Reserved0 = 0;
    slot->KernelVa = (UINT64)(ULONG_PTR)systemAddress;
    slot->Capacity = capacity;
    slot->Flags = 0;

    (VOID)ControlSlotSubmit(Session,
                            Request,
                            message,
                            88,
                            Input->Header.TargetId,
                            TRUE,
                            (ULONG_PTR)sizeof(YUMEDISK_DISK_EVENT));

    ControlMiniportFreeMessage(buffer);
}

static
VOID
ControlHandleReadBatch(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_READ_BATCH request;
    PYUMEDISK_READ_BATCH forwarded;
    PYUMEDISK_MESSAGE message;
    ULONG payloadLength;
    ULONG expected;
    ULONG needed;
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    PVOID buffer;
    NTSTATUS status;

    payloadLength = Input->Header.PayloadLength;
    if (payloadLength < sizeof(YUMEDISK_READ_BATCH)) {
        CtlTrace("K:rb-1", payloadLength, (ULONG)sizeof(YUMEDISK_READ_BATCH));
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    request = (PYUMEDISK_READ_BATCH)Input->Payload;

    if (Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        CtlTrace("K:rb-2", Input->Header.TargetId, 0);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if ((request->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        CtlTrace("K:rb-3", request->AckCount, request->SlotCount);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    expected = (ULONG)YUMEDISK_READ_BATCH_SIZE(request->AckCount);
    if (payloadLength != expected) {
        CtlTrace("K:rb-4", payloadLength, expected);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if ((request->SlotCount > 0) && (Input->Header.TxId == 0)) {
        CtlTrace("K:rb-5", request->SlotCount, 0);
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlRetrieveOutputMapping(Request, &systemAddress, &capacity);
    if (!NT_SUCCESS(status)) {
        CtlTrace("K:rb-6", status, 0);
        WdfRequestComplete(Request, status);
        return;
    }
    if (capacity < YUMEDISK_READ_BATCH_EVENT_BASE_SIZE) {
        CtlTrace("K:rb-7", capacity, YUMEDISK_READ_BATCH_EVENT_BASE_SIZE);
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (request->SlotCount > 0) {
        needed = YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                 (request->SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
        if (needed > capacity) {
            CtlTrace("K:rb-8", needed, capacity);
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
    }

    CtlTrace("K:rb-ok", request->SlotCount, capacity);

    buffer = ControlMiniportAllocateMessage(
        (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength));
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header = Input->Header;
    message->Header.Size = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength);
    message->Header.Status = 0;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;
    message->Header.SessionId = ControlSessionGetId(Session);
    RtlCopyMemory(message->Payload, Input->Payload, payloadLength);

    forwarded = (PYUMEDISK_READ_BATCH)message->Payload;
    forwarded->KernelVa = (UINT64)(ULONG_PTR)systemAddress;
    forwarded->Capacity = capacity;

    (VOID)ControlSlotSubmit(Session,
                            Request,
                            message,
                            (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength),
                            Input->Header.TargetId,
                            FALSE,
                            capacity);

    ControlMiniportFreeMessage(buffer);
}

static
VOID
ControlHandleWriteBatch(
    _In_ PCTRL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_WRITE_BATCH request;
    PYUMEDISK_WRITE_BATCH forwarded;
    PYUMEDISK_MESSAGE message;
    ULONG payloadLength;
    ULONG expected;
    ULONG64 needed;
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    PVOID buffer;
    NTSTATUS status;

    payloadLength = Input->Header.PayloadLength;
    if (payloadLength < sizeof(YUMEDISK_WRITE_BATCH)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    request = (PYUMEDISK_WRITE_BATCH)Input->Payload;

    if (Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if ((request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    expected = (ULONG)(YUMEDISK_WRITE_BATCH_BASE_SIZE +
                       ((UINT64)request->AckCount *
                        sizeof(YUMEDISK_WRITE_ACK_RANGE)));
    if (payloadLength != expected) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if ((request->SlotCount > 0) && (Input->Header.TxId == 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlRetrieveOutputMapping(Request, &systemAddress, &capacity);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    if (capacity < YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (request->SlotCount > 0) {
        if (request->SlotCapacity <
            (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        needed = (ULONG64)YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE +
                 ((ULONG64)request->SlotCount * request->SlotCapacity);
        if (needed > capacity) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
    }

    buffer = ControlMiniportAllocateMessage(
        (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength));
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header = Input->Header;
    message->Header.Size = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength);
    message->Header.Status = 0;
    message->Header.Reserved0 = 0;
    message->Header.Reserved1 = 0;
    message->Header.SessionId = ControlSessionGetId(Session);
    RtlCopyMemory(message->Payload, Input->Payload, payloadLength);

    forwarded = (PYUMEDISK_WRITE_BATCH)message->Payload;
    forwarded->KernelVa = (UINT64)(ULONG_PTR)systemAddress;
    forwarded->Capacity = capacity;

    (VOID)ControlSlotSubmit(Session,
                            Request,
                            message,
                            (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadLength),
                            Input->Header.TargetId,
                            FALSE,
                            capacity);

    ControlMiniportFreeMessage(buffer);
}

VOID
ControlEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    WDFFILEOBJECT fileObject;
    PCTRL_SESSION session;
    PYUMEDISK_MESSAGE input;
    PVOID inputBuffer = NULL;
    size_t inputLength = 0;
    ULONG payloadLength = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode != IOCTL_YUMEDISK_APP_COMMAND) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    fileObject = WdfRequestGetFileObject(Request);
    session = (fileObject != NULL) ? ControlGetSessionContext(fileObject) : NULL;
    if (session == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(Request, 0, &inputBuffer, &inputLength);
    if (!NT_SUCCESS(status) ||
        (inputLength < YUMEDISK_MESSAGE_BASE_SIZE) ||
        (inputLength > MAXULONG)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    input = (PYUMEDISK_MESSAGE)inputBuffer;

    CtlTrace("K:in", input->Header.Command, (ULONG)inputLength);

    status = ControlValidateEnvelope(&input->Header,
                                     (ULONG)inputLength,
                                     &payloadLength);
    if (!NT_SUCCESS(status)) {
        CtlTrace("K:env", status, input->Header.PayloadLength);
        WdfRequestComplete(Request, status);
        return;
    }

    CtlTrace("K:cmd", input->Header.Command, payloadLength);

    switch (input->Header.Command) {
    case YumeDiskCommandQueryKmdfInfo:
        ControlHandleQueryKmdfInfo(session, Request, input);
        return;

    case YumeDiskCommandQueryScsiInfo:
        if (input->Header.Size < 60) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
        ControlForwardValidated(session, Request, input, ControlNameNone, 0);
        return;

    case YumeDiskCommandCreateDisk:
        ControlHandleCreateDisk(session, Request, input);
        return;

    case YumeDiskCommandRemoveDisk: {
        PYUMEDISK_REMOVE_DISK remove;

        if (payloadLength < sizeof(YUMEDISK_REMOVE_DISK)) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        remove = (PYUMEDISK_REMOVE_DISK)input->Payload;
        if ((input->Header.TargetId != remove->TargetId) ||
            (input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID)) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        ControlForwardValidated(session,
                                Request,
                                input,
                                ControlNameTarget,
                                remove->TargetId);
        return;
    }

    case YumeDiskCommandRemoveAllDisks:
        if ((input->Header.Flags & ~YUMEDISK_SESSION_CLOSE_FLAG) != 0) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        ControlForwardValidated(session, Request, input, ControlNameAll, 0);
        return;

    case YumeDiskCommandHeartbeat:
        ControlHandleHeartbeat(session, Request, input);
        return;

    case YumeDiskCommandNotifyDataChanged:
        if (payloadLength != 0) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        if (input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        ControlForwardValidated(session, Request, input, ControlNameNone, 0);
        return;

    case YumeDiskCommandCancelSlot: {
        PYUMEDISK_CANCEL_SLOT cancel;

        if (payloadLength != sizeof(YUMEDISK_CANCEL_SLOT)) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        cancel = (PYUMEDISK_CANCEL_SLOT)input->Payload;
        if ((cancel->SlotId == 0) ||
            (cancel->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) ||
            (cancel->TargetId != input->Header.TargetId) ||
            ((cancel->SlotType != YumeDiskSlotTypeRead) &&
             (cancel->SlotType != YumeDiskSlotTypeWrite))) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        ControlForwardValidated(session, Request, input, ControlNameNone, 0);
        return;
    }

    case YumeDiskCommandPostEventSlot:
        ControlHandlePostEventSlot(session, Request, input);
        return;

    case YumeDiskCommandReadBatch:
        ControlHandleReadBatch(session, Request, input);
        return;

    case YumeDiskCommandWriteBatch:
        ControlHandleWriteBatch(session, Request, input);
        return;

    case YumeDiskCommandAdoptStagingAck:
        if (payloadLength < sizeof(YUMEDISK_ADOPT_STAGING_ACK)) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        if (input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        ControlForwardValidated(session, Request, input, ControlNameNone, 0);
        return;

    /*
     * SubmitEventSlot, AttachControl and DetachControl are KMDF -> SCSI
     * commands only; the application never drives them.
     */
    case YumeDiskCommandSubmitEventSlot:
    case YumeDiskCommandAttachControl:
    case YumeDiskCommandDetachControl:
    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}
