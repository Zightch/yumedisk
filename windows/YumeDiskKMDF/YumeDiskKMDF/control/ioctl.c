/*++
    control/ioctl.c - IOCTL_YUMEDISK_APP_COMMAND dispatch.

    Envelope checks run for every command. CreateDisk and RemoveDisk are
    consumed here and turned into ConfigureUnit/RemoveUnit inside the disk
    node; every data-plane command is routed by the session-level TargetId to
    the disk node, which rewrites it to the adapter-local 0 before the
    miniport sees it.
--*/

#include "../bus/bus.h"
#include "../bus/disk.h"
#include "../control/message.h"
#include "../core/defs.h"
#include "../session/session.h"
#include "ioctl.h"

static
VOID
ControlHandleQueryKmdfInfo(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_MESSAGE response;
    PYUMEDISK_KMDF_INFO info;
    PVOID output = NULL;
    size_t outputLength = 0;
    ULONG size;

    if (Input->Header.PayloadLength != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    if (ControlSessionGetState(Session) != ControlSessionActive) {
        WdfRequestComplete(
            Request,
            ControlSessionStateStatus(ControlSessionGetState(Session)));
        return;
    }

    size = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO));
    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                                                   size,
                                                   &output,
                                                   &outputLength)) ||
        (outputLength < size)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    response = (PYUMEDISK_MESSAGE)output;
    RtlZeroMemory(response, size);
    response->Header.Size = size;
    response->Header.Command = YumeDiskCommandQueryKmdfInfo;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.TargetId = Input->Header.TargetId;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = sizeof(YUMEDISK_KMDF_INFO);

    info = (PYUMEDISK_KMDF_INFO)response->Payload;
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, size);
}

static
VOID
ControlHandleQueryScsiInfo(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_MESSAGE response;
    PYUMEDISK_SCSI_INFO info;
    PVOID output = NULL;
    size_t outputLength = 0;
    ULONG size;

    if (Input->Header.PayloadLength != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    size = (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_SCSI_INFO));
    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request,
                                                   size,
                                                   &output,
                                                   &outputLength)) ||
        (outputLength < size)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    /*
     * No adapter exists before the first disk is created, so the session
     * answers with the component version. Each child adapter repeats the
     * version in its own start report; the bus rejects a mismatch there.
     */
    response = (PYUMEDISK_MESSAGE)output;
    RtlZeroMemory(response, size);
    response->Header.Size = size;
    response->Header.Command = YumeDiskCommandQueryScsiInfo;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.TargetId = Input->Header.TargetId;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = sizeof(YUMEDISK_SCSI_INFO);

    info = (PYUMEDISK_SCSI_INFO)response->Payload;
    info->VersionBe = YUMEDISK_COMPONENT_VERSION_BE;
    RtlCopyMemory(info->AdapterSignature,
                  YUMEDISK_MINIPORT_SIGNATURE,
                  sizeof(YUMEDISK_MINIPORT_SIGNATURE));

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, size);
}

static
VOID
ControlHandleHeartbeat(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_MESSAGE response;
    PVOID output = NULL;
    size_t outputLength = 0;
    NTSTATUS status;

    if (Input->Header.PayloadLength != 0) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    if (ControlSessionGetState(Session) != ControlSessionActive) {
        WdfRequestComplete(
            Request,
            ControlSessionStateStatus(ControlSessionGetState(Session)));
        return;
    }
    if (ControlSessionGetId(Session) == 0) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    status = ControlRuntimeAdmitInFlight(Session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
            Request,
            (size_t)YUMEDISK_MESSAGE_BASE_SIZE,
            &output,
            &outputLength)) ||
        (outputLength < (size_t)YUMEDISK_MESSAGE_BASE_SIZE)) {
        ControlRuntimeReleaseInFlight(&Session->Runtime);
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    ControlSessionHeartbeat(Session);

    response = (PYUMEDISK_MESSAGE)output;
    RtlZeroMemory(response, YUMEDISK_MESSAGE_BASE_SIZE);
    response->Header.Size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
    response->Header.Command = YumeDiskCommandHeartbeat;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.TargetId = Input->Header.TargetId;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = 0;

    ControlRuntimeReleaseInFlight(&Session->Runtime);

    WdfRequestCompleteWithInformation(Request,
                                      STATUS_SUCCESS,
                                      (ULONG_PTR)YUMEDISK_MESSAGE_BASE_SIZE);
}

static
VOID
ControlHandleReadBatch(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_READ_BATCH request;
    PYUMEDISK_READ_BATCH forwarded;
    PCONTROL_DISK disk;
    PVOID buffer;
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    ULONG payloadLength;
    ULONG expected;
    ULONG needed;
    NTSTATUS status;

    payloadLength = Input->Header.PayloadLength;
    if (payloadLength < sizeof(YUMEDISK_READ_BATCH)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    request = (PYUMEDISK_READ_BATCH)Input->Payload;

    if ((Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) ||
        (request->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS) ||
        (request->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    expected = (ULONG)YUMEDISK_READ_BATCH_SIZE(request->AckCount);
    if (payloadLength != expected) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if ((request->SlotCount > 0) && (Input->Header.TxId == 0)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    status = ControlMessageRetrieveOutputMapping(Request,
                                                 &systemAddress,
                                                 &capacity);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    if (capacity < YUMEDISK_READ_BATCH_EVENT_BASE_SIZE) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (request->SlotCount > 0) {
        needed = YUMEDISK_READ_BATCH_EVENT_BASE_SIZE +
                 (request->SlotCount * (ULONG)sizeof(YUMEDISK_READ_SLOT_EVENT));
        if (needed > capacity) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
    }

    disk = ControlSessionFindDisk(Session, Input->Header.TargetId);
    if (disk == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
        return;
    }

    buffer = ControlDiskBuildForward(Session,
                                     disk,
                                     Input,
                                     Input->Header.Size);
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    forwarded = (PYUMEDISK_READ_BATCH)ControlMessageAt(buffer)->Payload;
    forwarded->KernelVa = (UINT64)(ULONG_PTR)systemAddress;
    forwarded->Capacity = capacity;

    (VOID)ControlSlotSubmit(Session,
                            disk,
                            Request,
                            buffer,
                            Input->Header.Size,
                            ControlSlotReadBatch,
                            capacity);

    ControlMessageFree(buffer);
}

static
VOID
ControlHandleWriteBatch(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_WRITE_BATCH request;
    PYUMEDISK_WRITE_BATCH forwarded;
    PCONTROL_DISK disk;
    PVOID buffer;
    PVOID systemAddress = NULL;
    ULONG capacity = 0;
    ULONG payloadLength;
    ULONG expected;
    ULONG64 needed;
    NTSTATUS status;

    payloadLength = Input->Header.PayloadLength;
    if (payloadLength < sizeof(YUMEDISK_WRITE_BATCH)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    request = (PYUMEDISK_WRITE_BATCH)Input->Payload;

    if ((Input->Header.TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) ||
        (request->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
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

    status = ControlMessageRetrieveOutputMapping(Request,
                                                 &systemAddress,
                                                 &capacity);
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

    disk = ControlSessionFindDisk(Session, Input->Header.TargetId);
    if (disk == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
        return;
    }

    buffer = ControlDiskBuildForward(Session,
                                     disk,
                                     Input,
                                     Input->Header.Size);
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    forwarded = (PYUMEDISK_WRITE_BATCH)ControlMessageAt(buffer)->Payload;
    forwarded->KernelVa = (UINT64)(ULONG_PTR)systemAddress;
    forwarded->Capacity = capacity;

    (VOID)ControlSlotSubmit(Session,
                            disk,
                            Request,
                            buffer,
                            Input->Header.Size,
                            ControlSlotWriteBatch,
                            capacity);

    ControlMessageFree(buffer);
}

static
VOID
ControlHandleCancelSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    PYUMEDISK_CANCEL_SLOT cancel;
    PCONTROL_DISK disk;
    PVOID buffer;

    if (Input->Header.PayloadLength != sizeof(YUMEDISK_CANCEL_SLOT)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    cancel = (PYUMEDISK_CANCEL_SLOT)Input->Payload;
    if ((cancel->SlotId == 0) ||
        (cancel->TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) ||
        (cancel->TargetId != Input->Header.TargetId) ||
        ((cancel->SlotType != YumeDiskSlotTypeRead) &&
         (cancel->SlotType != YumeDiskSlotTypeWrite))) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    disk = ControlSessionFindDisk(Session, cancel->TargetId);
    if (disk == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
        return;
    }

    buffer = ControlDiskBuildForward(Session,
                                     disk,
                                     Input,
                                     Input->Header.Size);
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    (VOID)ControlSlotSubmit(Session,
                            disk,
                            Request,
                            buffer,
                            Input->Header.Size,
                            ControlSlotCancel,
                            0);

    ControlMessageFree(buffer);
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
    PCONTROL_SESSION session;
    PYUMEDISK_MESSAGE input;
    PVOID inputBuffer = NULL;
    size_t inputLength = 0;
    ULONG payloadLength = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /* 子适配器的启动上报：内核侧通道，没有会话、没有文件对象。 */
    if (IoControlCode == IOCTL_YUMEDISK_ADAPTER_STATE) {
        ControlBusHandleAdapterState(
            ControlGetDeviceContext(WdfIoQueueGetDevice(Queue)),
            Request);
        return;
    }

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

    status = ControlMessageValidateEnvelope(&input->Header,
                                            (ULONG)inputLength,
                                            &payloadLength);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    switch (input->Header.Command) {
    case YumeDiskCommandQueryKmdfInfo:
        ControlHandleQueryKmdfInfo(session, Request, input);
        return;

    case YumeDiskCommandQueryScsiInfo:
        ControlHandleQueryScsiInfo(session, Request, input);
        return;

    case YumeDiskCommandCreateDisk:
        ControlDiskCreate(session, Request, input);
        return;

    case YumeDiskCommandRemoveDisk:
        ControlDiskRemove(session, Request, input);
        return;

    case YumeDiskCommandRemoveAllDisks:
        ControlSessionRemoveAllDisks(session, Request, input);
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
        (VOID)ControlDiskForwardSync(session,
                                     input,
                                     input->Header.Size,
                                     Request);
        return;

    case YumeDiskCommandCancelSlot:
        ControlHandleCancelSlot(session, Request, input);
        return;

    case YumeDiskCommandPostEventSlot:
        ControlSessionPostEventSlot(session, Request, input);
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
        (VOID)ControlDiskForwardSync(session,
                                     input,
                                     input->Header.Size,
                                     Request);
        return;

    /*
     * SubmitEventSlot, AttachControl, DetachControl, ConfigureUnit,
     * RemoveUnit and WatchUnitStop are KMDF -> SCSI commands only.
     */
    case YumeDiskCommandSubmitEventSlot:
    case YumeDiskCommandAttachControl:
    case YumeDiskCommandDetachControl:
    case YumeDiskCommandConfigureUnit:
    case YumeDiskCommandRemoveUnit:
    case YumeDiskCommandWatchUnitStop:
    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}
