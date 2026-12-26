/*++
    control/ioctl.c - IOCTL_YUMEDISK_APP_COMMAND dispatch.

    Envelope checks run for every command. CreateDisk and RemoveDisk are
    consumed here and turned into ConfigureUnit/RemoveUnit inside the disk
    node; every data-plane command is routed by the session-level DiskHandle to
    the disk node, which rewrites it to the adapter-local 0 before the
    miniport sees it.
--*/

#include "../bus/bus.h"
#include "../bus/disk.h"
#include "../control/message.h"
#include "../session/event.h"
#include "../session/session.h"
#include "../transport/runtime.h"
#include "../transport/slot.h"
#include "ioctl.h"

/* QueryKmdfInfo uses the driver's full response struct as the local build
   buffer; only min(output capacity, response size) bytes are copied out. */
typedef struct _CONTROL_KMDF_INFO_RESPONSE {
    YUMEDISK_HEADER Header;
    YUMEDISK_KMDF_INFO Info;
} CONTROL_KMDF_INFO_RESPONSE, *PCONTROL_KMDF_INFO_RESPONSE;

C_ASSERT(sizeof(CONTROL_KMDF_INFO_RESPONSE) ==
         YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_KMDF_INFO));

/*
 * 短命令的输出缓冲长度要求。返回 0 表示这条命令不走统一预取：数据面命令用
 * 输出 MDL 的映射规则；QueryKmdfInfo 由处理器读取实际输出缓冲，按完整响应
 * 与实际缓冲长度的较小值拷贝。返回非 0 的命令在信封校验之后、命令分发之前
 * 统一取一次输出缓冲，取不到就在产生任何副作用之前以 STATUS_BUFFER_TOO_SMALL
 * 完成 IOCTL。
 */
static
ULONG
ControlShortCommandOutputSize(
    _In_ ULONG Command)
{
    switch (Command) {
    case YumeDiskCommandCreateDisk:
    case YumeDiskCommandRemoveDisk:
    case YumeDiskCommandCloseSession:
    case YumeDiskCommandRemoveAllDisks:
    case YumeDiskCommandHeartbeat:
    case YumeDiskCommandNotifyDataChanged:
    case YumeDiskCommandStopResponse:
        return (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;

    default:
        return 0;
    }
}

static
VOID
ControlHandleQueryKmdfInfo(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ size_t OutputCapacity)
{
    CONTROL_KMDF_INFO_RESPONSE response;
    PVOID output = NULL;
    size_t outputLength = 0;
    size_t copySize;
    ULONG responseSize = (ULONG)sizeof(response);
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

    if (OutputCapacity == 0) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(Request, 1, &output, &outputLength);
    if (!NT_SUCCESS(status) || (output == NULL)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (outputLength > OutputCapacity) {
        outputLength = OutputCapacity;
    }

    RtlZeroMemory(&response, sizeof(response));
    response.Header.Size = responseSize;
    response.Header.Command = YumeDiskCommandQueryKmdfInfo;
    response.Header.Status = STATUS_SUCCESS;
    response.Header.SessionId = ControlSessionGetId(Session);
    response.Header.TxId = Input->Header.TxId;
    response.Header.DiskHandle = Input->Header.DiskHandle;
    response.Header.Flags = Input->Header.Flags;
    response.Header.PayloadLength = sizeof(YUMEDISK_KMDF_INFO);
    response.Info.VersionBe = YUMEDISK_COMPONENT_VERSION_BE;
    response.Info.MaxDisks = CONTROL_MAX_DISKS;

    copySize = (outputLength < responseSize) ? outputLength : responseSize;
    if (copySize != 0) {
        RtlCopyMemory(output, &response, copySize);
    }
    if (outputLength < responseSize) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }

    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, responseSize);
}

static
VOID
ControlHandleHeartbeat(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Output)
{
    PYUMEDISK_MESSAGE response;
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

    ControlSessionHeartbeat(Session);

    response = (PYUMEDISK_MESSAGE)Output;
    RtlZeroMemory(response, YUMEDISK_MESSAGE_BASE_SIZE);
    response->Header.Size = (ULONG)YUMEDISK_MESSAGE_BASE_SIZE;
    response->Header.Command = YumeDiskCommandHeartbeat;
    response->Header.Status = STATUS_SUCCESS;
    response->Header.SessionId = ControlSessionGetId(Session);
    response->Header.TxId = Input->Header.TxId;
    response->Header.DiskHandle = Input->Header.DiskHandle;
    response->Header.Flags = Input->Header.Flags;
    response->Header.PayloadLength = 0;

    ControlRuntimeReleaseInFlight(&Session->Runtime);

    WdfRequestCompleteWithInformation(Request,
                                      STATUS_SUCCESS,
                                      (ULONG_PTR)YUMEDISK_MESSAGE_BASE_SIZE);
}

/* Keep the application's batch identity before rewriting the local target. */
static VOID
ControlForwardBatch(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input,
    _In_ PVOID Address,
    _In_ ULONG Capacity)
{
    ULONG64 generation;
    PCONTROL_DISK disk;
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CANCEL_SLOT cancel = &ControlGetBatchContext(Request)->Cancel;

    disk = ControlSessionFindDisk(Session, Input->Header.DiskHandle, &generation);
    if (disk == NULL) {
        WdfRequestComplete(Request, STATUS_NOT_FOUND);
        return;
    }
    buffer = ControlDiskBuildForward(Session, Input, Input->Header.Size);
    if (buffer == NULL) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    cancel->SlotId = Input->Header.TxId;
    cancel->DiskHandle = Input->Header.DiskHandle;
    message = ControlMessageAt(buffer);
    if (message->Header.Command == YumeDiskCommandReadBatch) {
        PYUMEDISK_READ_BATCH read = (PYUMEDISK_READ_BATCH)message->Payload;
        cancel->SlotType = YumeDiskSlotTypeRead;
        read->KernelVa = (UINT64)(ULONG_PTR)Address;
        read->Capacity = Capacity;
    } else {
        PYUMEDISK_WRITE_BATCH write = (PYUMEDISK_WRITE_BATCH)message->Payload;
        cancel->SlotType = YumeDiskSlotTypeWrite;
        write->KernelVa = (UINT64)(ULONG_PTR)Address;
        write->Capacity = Capacity;
    }

    /* Submission owns Request even on rejection. Only buffer is ours now. */
    (VOID)ControlSlotSubmit(disk, generation, Request, buffer, message->Header.Size,
                            ControlSlotBatch, Capacity);
    ControlMessageFree(buffer);
}

static VOID
ControlHandleBatch(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    ULONG length = Input->Header.PayloadLength;
    ULONG slots;
    ULONG stride;
    ULONG base;
    ULONG capacity;
    PVOID address;
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    BOOLEAN write = (Input->Header.Command == YumeDiskCommandWriteBatch);

    if (Input->Header.DiskHandle == 0) {
        goto reject;
    }
    if (write) {
        const YUMEDISK_WRITE_BATCH *batch = (const YUMEDISK_WRITE_BATCH *)Input->Payload;
        if ((length < sizeof(*batch)) || batch->Reserved2 || (batch->AckCount > YUMEDISK_WRITE_BATCH_MAX_ACKS) ||
            (batch->SlotCount > YUMEDISK_WRITE_BATCH_MAX_SLOTS) ||
            (length != YUMEDISK_WRITE_BATCH_REQUEST_SIZE(batch->AckCount))) {
            goto reject;
        }
        slots = batch->SlotCount;
        stride = batch->SlotCapacity;
        base = YUMEDISK_WRITE_BATCH_SLOT_BASE_SIZE;
    } else {
        const YUMEDISK_READ_BATCH *batch = (const YUMEDISK_READ_BATCH *)Input->Payload;
        if ((length < sizeof(*batch)) || (batch->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS) ||
            (batch->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS) ||
            (length != YUMEDISK_READ_BATCH_SIZE(batch->AckCount))) {
            goto reject;
        }
        slots = batch->SlotCount;
        stride = sizeof(YUMEDISK_READ_SLOT_EVENT);
        base = YUMEDISK_READ_BATCH_EVENT_BASE_SIZE;
    }
    if ((slots != 0) && (Input->Header.TxId == 0)) {
        goto reject;
    }
    status = ControlMessageRetrieveOutputMapping(Request, &address, &capacity);
    if (!NT_SUCCESS(status)) {
        goto reject;
    }
    /* ACK-only submissions still return the fixed result header. */
    if ((write && (slots != 0) && (stride < (ULONG)YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) ||
        ((ULONG64)base + (ULONG64)slots * stride > capacity)) {
        status = STATUS_BUFFER_TOO_SMALL;
        goto reject;
    }
    ControlForwardBatch(Session, Request, Input, address, capacity);
    return;

reject:
    WdfRequestComplete(Request, status);
}

static VOID
ControlHandleCancelSlot(
    _In_ PCONTROL_SESSION Session,
    _In_ WDFREQUEST Request,
    _In_ PYUMEDISK_MESSAGE Input)
{
    const YUMEDISK_CANCEL_SLOT *cancel = (const YUMEDISK_CANCEL_SLOT *)Input->Payload;
    PCONTROL_DISK disk;
    ULONG64 generation;

    if ((Input->Header.PayloadLength != sizeof(*cancel)) || (cancel->SlotId == 0) ||
        (cancel->DiskHandle == 0) || (cancel->DiskHandle != Input->Header.DiskHandle) ||
        ((cancel->SlotType != YumeDiskSlotTypeRead) &&
         (cancel->SlotType != YumeDiskSlotTypeWrite))) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    disk = ControlSessionFindDisk(Session, cancel->DiskHandle, &generation);
    WdfRequestComplete(Request, disk == NULL ? STATUS_NOT_FOUND :
        ControlSlotCancelBatch(disk, generation, cancel));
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
    PVOID outputBuffer = NULL;
    size_t inputLength = 0;
    size_t outputLength = 0;
    ULONG payloadLength = 0;
    ULONG shortOutputSize;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /* 子适配器的启动上报：内核侧通道，没有会话、没有文件对象。 */
    if (IoControlCode == IOCTL_YUMEDISK_ADAPTER_STATE) {
        ControlBusHandleAdapterState(
            ControlGetDeviceContext(WdfIoQueueGetDevice(Queue)),
            Request);
        return;
    }

    /* 子适配器 ConfigureUnit 之后的两段握手；同样没有会话。 */
    if (IoControlCode == IOCTL_YUMEDISK_PREPARE_READY) {
        ControlBusHandlePrepareReady(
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

    /* Only the initial query has no session id. Session commands have no disk. */
    if (input->Header.SessionId != (input->Header.Command == YumeDiskCommandQueryKmdfInfo
                                    ? 0 : ControlSessionGetId(session))) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    switch (input->Header.Command) {
    case YumeDiskCommandQueryKmdfInfo:
    case YumeDiskCommandHeartbeat:
    case YumeDiskCommandRemoveAllDisks:
    case YumeDiskCommandCloseSession:
    case YumeDiskCommandPostEventSlot:
        if (input->Header.DiskHandle != 0) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        break;
    }

    /*
     * 短命令的输出缓冲在分发之前统一取一次：取不到就让 IOCTL 失败，此时这条
     * 命令还没有产生任何副作用。检查放在信封校验之后，命令自身仍然拿到
     * Header.Command 决定所需长度。
     */
    shortOutputSize = ControlShortCommandOutputSize(input->Header.Command);
    if (shortOutputSize != 0) {
        status = WdfRequestRetrieveOutputBuffer(Request,
                                                (size_t)shortOutputSize,
                                                &outputBuffer,
                                                &outputLength);
        if (!NT_SUCCESS(status) || (outputLength < (size_t)shortOutputSize)) {
            WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
            return;
        }
    }

    switch (input->Header.Command) {
    case YumeDiskCommandQueryKmdfInfo:
        ControlHandleQueryKmdfInfo(session, Request, input, OutputBufferLength);
        return;

    case YumeDiskCommandCreateDisk:
        ControlDiskCreate(session, Request, input, outputBuffer);
        return;

    case YumeDiskCommandRemoveDisk:
        ControlDiskRemove(session, Request, input, outputBuffer);
        return;

    case YumeDiskCommandCloseSession:
    case YumeDiskCommandRemoveAllDisks:
        if (payloadLength) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            status = input->Header.Command == YumeDiskCommandCloseSession
                ? ControlSessionClose(session) : ControlSessionRemoveAllDisks(session);
        }
        ControlMessageCompleteShort(session, Request, input, outputBuffer, FALSE, status);
        return;

    case YumeDiskCommandHeartbeat:
        ControlHandleHeartbeat(session, Request, input, outputBuffer);
        return;

    case YumeDiskCommandNotifyDataChanged:
    case YumeDiskCommandStopResponse:
        if ((input->Header.DiskHandle == 0) ||
            (payloadLength != (input->Header.Command == YumeDiskCommandStopResponse
                               ? sizeof(YUMEDISK_STOP_RESPONSE) : 0))) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        if (input->Header.Command == YumeDiskCommandStopResponse) {
            ControlSessionStopResponse(session, Request, input, outputBuffer);
        } else {
            ControlDiskForwardSync(session, input, Request, outputBuffer);
        }
        return;

    case YumeDiskCommandCancelSlot:
        ControlHandleCancelSlot(session, Request, input);
        return;

    case YumeDiskCommandPostEventSlot:
        ControlSessionPostEventSlot(session, Request, input);
        return;

    case YumeDiskCommandReadBatch:
    case YumeDiskCommandWriteBatch:
        ControlHandleBatch(session, Request, input);
        return;

    /*
     * DetachControl, ConfigureUnit, RemoveUnit and
     * WatchUnitStop are KMDF -> SCSI commands only.
     */
    case YumeDiskCommandDetachControl:
    case YumeDiskCommandConfigureUnit:
    case YumeDiskCommandRemoveUnit:
    case YumeDiskCommandWatchUnitStop:
    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}
