#include "transport.h"

#include <ntddscsi.h>

#include "..\core\memory.h"
#include "..\session\session.h"
#include "runtime.h"

_IRQL_requires_max_(PASSIVE_LEVEL)
NTSYSAPI
NTSTATUS
NTAPI
ZwCreateEvent(
    _Out_ PHANDLE EventHandle,
    _In_ ACCESS_MASK DesiredAccess,
    _In_opt_ POBJECT_ATTRIBUTES ObjectAttributes,
    _In_ EVENT_TYPE EventType,
    _In_ BOOLEAN InitialState
);

_When_(Timeout == NULL, _IRQL_requires_max_(APC_LEVEL))
_When_(Timeout->QuadPart != 0, _IRQL_requires_max_(APC_LEVEL))
_When_(Timeout->QuadPart == 0, _IRQL_requires_max_(DISPATCH_LEVEL))
NTSYSAPI
NTSTATUS
NTAPI
ZwWaitForSingleObject(
    _In_ HANDLE Handle,
    _In_ BOOLEAN Alertable,
    _In_opt_ PLARGE_INTEGER Timeout
);

static const GUID ControlStoragePortGuid = {
    0x2accfe60, 0xc130, 0x11d2, { 0xb0, 0x82, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};

static
NTSTATUS
ControlCompleteAsyncSlotRequest(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest,
    _In_ NTSTATUS Status
)
{
    ULONG_PTR completionInformation;

    completionInformation = 0;
    if (NT_SUCCESS(Status)) {
        if (AsyncRequest->Command == YumeDiskCommandReadBatch) {
            /* The batch result (RESULT and its event array) is written into the
               output buffer itself, so the app never looks at the information
               value; report the buffer size for symmetry with the other slot
               commands. */
            completionInformation = AsyncRequest->DirectBufferSize;
        } else if (AsyncRequest->Command == YumeDiskCommandSubmitEventSlot) {
            if (AsyncRequest->DirectBuffer != NULL &&
                AsyncRequest->DirectBufferSize >= sizeof(YUMEDISK_DISK_EVENT)) {
                completionInformation = sizeof(YUMEDISK_DISK_EVENT);
            } else {
                Status = STATUS_DEVICE_PROTOCOL_ERROR;
            }
        } else if (AsyncRequest->SlotType == YumeDiskSlotTypeWrite) {
            if (AsyncRequest->DirectBuffer != NULL &&
                AsyncRequest->DirectBufferSize >= YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE) {
                PYUMEDISK_WRITE_SLOT_HEADER writeHeader;

                writeHeader = (PYUMEDISK_WRITE_SLOT_HEADER)AsyncRequest->DirectBuffer;
                if ((size_t)writeHeader->DataLength <=
                    (AsyncRequest->DirectBufferSize - YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE)) {
                    completionInformation = YUMEDISK_WRITE_SLOT_HEADER_BASE_SIZE + writeHeader->DataLength;
                } else {
                    Status = STATUS_DEVICE_PROTOCOL_ERROR;
                }
            } else {
                Status = STATUS_DEVICE_PROTOCOL_ERROR;
            }
        } else {
            Status = STATUS_INVALID_PARAMETER;
        }
    }

    WdfRequestCompleteWithInformation(AsyncRequest->Request, Status, completionInformation);
    ControlSessionReleaseSlot(AsyncRequest->SessionContext);
    return Status;
}

/* Completion callback of the direct control endpoint. CompletionContext is the
   request that named itself when it submitted, so the callback always speaks for
   the submission it was given rather than for the session as a whole. The
   miniport runs it from whichever context settles the slot, up to DISPATCH_LEVEL,
   so it must not take a WDF wait lock or touch anything pageable.

   Claiming ActiveToken is what makes a repeat or a late call harmless: it matches
   only while this object is waiting for exactly this submission, and the claim
   clears it, so a second call for the same token finds nothing. */
_Function_class_(YUMEDISK_CONTROL_COMPLETE_ROUTINE)
static
VOID
ControlCompleteDirectSlot(
    _In_ UINT64 CompletionContext,
    _In_ UINT64 Token,
    _In_ NTSTATUS Status
)
{
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    PCTRL_FILE_CONTEXT context;
    UINT64 completionTick;
    LONG ownerState;

    asyncRequest = (PCTRL_ASYNC_SLOT_REQUEST)(ULONG_PTR)CompletionContext;
    if (asyncRequest == NULL) {
        return;
    }

    if ((UINT64)InterlockedCompareExchange64(
            &asyncRequest->ActiveToken,
            0,
            (LONG64)Token) != Token) {
        return;
    }

    context = asyncRequest->SessionContext;
    completionTick = ControlProbeQueryTicks();
    asyncRequest->CompletionStatus = Status;
    ownerState = InterlockedCompareExchange(&asyncRequest->CompletionState, 2, 0);
    if (ownerState == 1) {
        (VOID)ControlCompleteAsyncSlotRequest(asyncRequest, Status);
        ControlTransportRuntimeReleaseSlotRequest(asyncRequest);
    }

    if (context != NULL) {
        InterlockedAdd64(
            &context->PathProbe.CompletionTicks,
            (LONG64)(ControlProbeQueryTicks() - completionTick));
    }
}

/* Hand one prepared slot message to the miniport through the direct control
   endpoint. Both proxy functions below end here, so the handshake that lets the
   miniport complete inline lives in one place: CompletionState == 1 means this
   call owns the request and waits for the callback, == 2 means the callback ran
   first and left the request here. Anything but STATUS_PENDING means the token
   was not kept, so no callback is coming and the request is settled here.

   The call also names the request as the completion context, because a slot can
   be settled long after this call returns and the callback then has nothing but
   the context and the token to find the submission it belongs to. */
static
NTSTATUS
ControlSubmitSlotMessage(
    _Inout_ PCTRL_ASYNC_SLOT_REQUEST AsyncRequest
)
{
    PCTRL_FILE_CONTEXT context;
    PYUMEDISK_CONTROL_SUBMIT_ROUTINE submit;
    UINT64 token;
    NTSTATUS status;
    LONG ownerState;
    UINT64 callTick;

    context = AsyncRequest->SessionContext;
    submit = (PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)context->ControlSubmitRoutine;
    token = ControlTransportRuntimeNextToken(context);
    if (submit == NULL || token == 0ull) {
        (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, STATUS_DEVICE_NOT_READY);
        ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
        return STATUS_SUCCESS;
    }

    AsyncRequest->CompletionState = 0;
    AsyncRequest->CompletionStatus = STATUS_UNSUCCESSFUL;
    (VOID)InterlockedExchange64(&AsyncRequest->ActiveToken, (LONG64)token);

    callTick = ControlProbeQueryTicks();
    status = submit(
        context->ControlMiniportContext,
        (UINT64)(ULONG_PTR)AsyncRequest,
        (PYUMEDISK_MESSAGE)AsyncRequest->MessageBuffer,
        AsyncRequest->MessageBufferSize,
        token);
    InterlockedAdd64(
        &context->PathProbe.CallDriverTicks,
        (LONG64)(ControlProbeQueryTicks() - callTick));
    InterlockedIncrement64(&context->PathProbe.SlotSamples);

    ownerState = InterlockedCompareExchange(&AsyncRequest->CompletionState, 1, 0);
    if (ownerState == 2) {
        (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, AsyncRequest->CompletionStatus);
        ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
        return STATUS_SUCCESS;
    }

    if (status == STATUS_PENDING) {
        return STATUS_PENDING;
    }

    (VOID)InterlockedExchange64(&AsyncRequest->ActiveToken, 0);
    (VOID)ControlCompleteAsyncSlotRequest(AsyncRequest, status);
    ControlTransportRuntimeReleaseSlotRequest(AsyncRequest);
    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlSendPreparedMiniportBuffer(
    _In_ HANDLE Handle,
    _In_ HANDLE EventHandle,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Inout_updates_bytes_(IoctlBufferSize) PUCHAR IoctlBuffer,
    _In_ ULONG IoctlBufferSize,
    _Out_ ULONG* BytesReturned
)
{
    PSRB_IO_CONTROL srbIoControl;
    IO_STATUS_BLOCK ioStatus;
    NTSTATUS status;
    ULONG transferLength;
    PYUMEDISK_MESSAGE message;

    *BytesReturned = 0;

    if (Handle == NULL ||
        EventHandle == NULL ||
        Buffer == NULL ||
        IoctlBuffer == NULL ||
        BufferCapacity < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        BufferCapacity > MAXULONG - sizeof(SRB_IO_CONTROL) ||
        IoctlBufferSize < sizeof(SRB_IO_CONTROL) + BufferCapacity ||
        InputLength < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        InputLength > BufferCapacity) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(IoctlBuffer, IoctlBufferSize);
    srbIoControl = (PSRB_IO_CONTROL)IoctlBuffer;
    srbIoControl->HeaderLength = sizeof(SRB_IO_CONTROL);
    srbIoControl->Timeout = YUMEDISK_MINIPORT_TIMEOUT_SEC;
    srbIoControl->ControlCode = YUMEDISK_MINIPORT_CONTROL_CODE;
    srbIoControl->Length = BufferCapacity;
    RtlCopyMemory(srbIoControl->Signature, YUMEDISK_MINIPORT_SIGNATURE, sizeof(srbIoControl->Signature));
    RtlCopyMemory(srbIoControl + 1, Buffer, InputLength);

    status = ZwDeviceIoControlFile(
        Handle,
        EventHandle,
        NULL,
        NULL,
        &ioStatus,
        IOCTL_SCSI_MINIPORT,
        IoctlBuffer,
        IoctlBufferSize,
        IoctlBuffer,
        IoctlBufferSize);
    if (status == STATUS_PENDING) {
        status = ZwWaitForSingleObject(EventHandle, FALSE, NULL);
        if (NT_SUCCESS(status)) {
            status = ioStatus.Status;
        }
    } else if (NT_SUCCESS(status)) {
        status = ioStatus.Status;
    }

    if (NT_SUCCESS(status)) {
        if (ioStatus.Information < sizeof(SRB_IO_CONTROL) + YUMEDISK_MESSAGE_BASE_SIZE) {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        } else {
            transferLength = (ULONG)min(
                (ULONG_PTR)(ioStatus.Information - sizeof(SRB_IO_CONTROL)),
                (ULONG_PTR)BufferCapacity);
            RtlCopyMemory(Buffer, srbIoControl + 1, transferLength);
            *BytesReturned = transferLength;

            message = (PYUMEDISK_MESSAGE)Buffer;
            if (transferLength < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
                message->Header.Size > transferLength) {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
            } else {
                status = (NTSTATUS)srbIoControl->ReturnCode;
            }
        }
    }

    return status;
}

static
NTSTATUS
ControlSendMiniportBuffer(
    _In_ HANDLE Handle,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
)
{
    ULONG ioctlBufferSize;
    PUCHAR ioctlBuffer;
    OBJECT_ATTRIBUTES eventAttributes;
    HANDLE eventHandle;
    NTSTATUS status;

    *BytesReturned = 0;

    if (Handle == NULL ||
        Buffer == NULL ||
        BufferCapacity < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        BufferCapacity > MAXULONG - sizeof(SRB_IO_CONTROL) ||
        InputLength < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        InputLength > BufferCapacity) {
        return STATUS_INVALID_PARAMETER;
    }

    ioctlBufferSize = sizeof(SRB_IO_CONTROL) + BufferCapacity;
    ioctlBuffer = (PUCHAR)ControlAlloc(ioctlBufferSize);
    if (ioctlBuffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeObjectAttributes(
        &eventAttributes,
        NULL,
        OBJ_KERNEL_HANDLE,
        NULL,
        NULL);
    status = ZwCreateEvent(
        &eventHandle,
        SYNCHRONIZE | EVENT_MODIFY_STATE,
        &eventAttributes,
        NotificationEvent,
        FALSE);
    if (!NT_SUCCESS(status)) {
        ControlFree(ioctlBuffer);
        return status;
    }

    status = ControlSendPreparedMiniportBuffer(
        Handle,
        eventHandle,
        Buffer,
        InputLength,
        BufferCapacity,
        ioctlBuffer,
        ioctlBufferSize,
        BytesReturned);

    ZwClose(eventHandle);
    ControlFree(ioctlBuffer);
    return status;
}

static
NTSTATUS
ControlProbeMiniportHandle(
    _In_ HANDLE Handle
)
{
    UCHAR buffer[YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_SCSI_INFO)];
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_SCSI_INFO info;
    ULONG bytesReturned;
    NTSTATUS status;

    RtlZeroMemory(buffer, sizeof(buffer));
    message = (PYUMEDISK_MESSAGE)buffer;
    message->Header.Size = sizeof(buffer);
    message->Header.Command = YumeDiskCommandQueryScsiInfo;

    status = ControlSendMiniportBuffer(
        Handle,
        buffer,
        YUMEDISK_MESSAGE_BASE_SIZE,
        sizeof(buffer),
        &bytesReturned);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (bytesReturned < YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_SCSI_INFO)) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    info = (PYUMEDISK_SCSI_INFO)message->Payload;
    if (RtlCompareMemory(
            info->AdapterSignature,
            YUMEDISK_MINIPORT_SIGNATURE,
            sizeof(info->AdapterSignature)) != sizeof(info->AdapterSignature)) {
        return STATUS_NOT_FOUND;
    }

    if (info->VersionBe != YUMEDISK_COMPONENT_VERSION_BE) {
        return STATUS_REVISION_MISMATCH;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
ControlOpenMiniportHandle(
    _Out_ HANDLE* Handle,
    _Out_opt_ PFILE_OBJECT* FileObject,
    _Out_opt_ PDEVICE_OBJECT* DeviceObject
)
{
    PWSTR interfaces;
    PWSTR current;
    NTSTATUS status;

    *Handle = NULL;
    if (FileObject != NULL) {
        *FileObject = NULL;
    }
    if (DeviceObject != NULL) {
        *DeviceObject = NULL;
    }

    interfaces = NULL;
    status = IoGetDeviceInterfaces((LPGUID)&ControlStoragePortGuid, NULL, 0, &interfaces);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = STATUS_NO_SUCH_DEVICE;
    current = interfaces;
    while (*current != UNICODE_NULL) {
        UNICODE_STRING deviceName;
        OBJECT_ATTRIBUTES attributes;
        IO_STATUS_BLOCK ioStatus;
        HANDLE handle;
        PFILE_OBJECT fileObject;
        PDEVICE_OBJECT deviceObject;
        NTSTATUS openStatus;

        RtlInitUnicodeString(&deviceName, current);
        InitializeObjectAttributes(
            &attributes,
            &deviceName,
            OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
            NULL,
            NULL);

        openStatus = ZwCreateFile(
            &handle,
            GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE,
            &attributes,
            &ioStatus,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN,
            FILE_NON_DIRECTORY_FILE,
            NULL,
            0);
        if (NT_SUCCESS(openStatus)) {
            openStatus = ControlProbeMiniportHandle(handle);
            if (NT_SUCCESS(openStatus)) {
                fileObject = NULL;
                deviceObject = NULL;
                openStatus = ObReferenceObjectByHandle(
                    handle,
                    0,
                    NULL,
                    KernelMode,
                    (PVOID*)&fileObject,
                    NULL);
                if (NT_SUCCESS(openStatus)) {
                    deviceObject = IoGetRelatedDeviceObject(fileObject);
                    if (deviceObject == NULL) {
                        ObDereferenceObject(fileObject);
                        fileObject = NULL;
                        openStatus = STATUS_NO_SUCH_DEVICE;
                    }
                }
            } else {
                fileObject = NULL;
                deviceObject = NULL;
            }

            if (NT_SUCCESS(openStatus)) {
                *Handle = handle;
                if (FileObject != NULL) {
                    *FileObject = fileObject;
                }
                if (DeviceObject != NULL) {
                    *DeviceObject = deviceObject;
                }
                status = STATUS_SUCCESS;
                break;
            }

            ZwClose(handle);
        }

        current += wcslen(current) + 1;
    }

    ExFreePool(interfaces);
    return status;
}

NTSTATUS
ControlSubmitSyncMessage(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(MessageSize) PYUMEDISK_MESSAGE Message,
    _In_ ULONG MessageSize,
    _Out_ ULONG* BytesReturned
)
{
    PYUMEDISK_CONTROL_SUBMIT_ROUTINE submit;
    UINT64 token;
    NTSTATUS status;

    *BytesReturned = 0;
    if (Context == NULL || Context->MiniportHandle == NULL || Message == NULL ||
        MessageSize < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) {
        return STATUS_INVALID_PARAMETER;
    }

    submit = (PYUMEDISK_CONTROL_SUBMIT_ROUTINE)(ULONG_PTR)Context->ControlSubmitRoutine;
    token = ControlTransportRuntimeNextToken(Context);
    if (submit == NULL || token == 0ull) {
        return STATUS_DEVICE_NOT_READY;
    }

    /* The message pointer doubles as the completion context: this command has
       no deferred completion by contract, so it is only used to satisfy the
       endpoint's non-zero check and to keep the miniport's owner bookkeeping
       uniform with the slot messages. */
    status = submit(
        Context->ControlMiniportContext,
        (UINT64)(ULONG_PTR)Message,
        Message,
        MessageSize,
        token);
    if (status == STATUS_PENDING) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    if (NT_SUCCESS(status)) {
        if (Message->Header.Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
            Message->Header.Size > MessageSize) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }

        *BytesReturned = Message->Header.Size;
    }

    return status;
}

NTSTATUS
ControlProxyCommand(
    _In_ PCTRL_FILE_CONTEXT Context,
    _Inout_updates_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG InputLength,
    _In_ ULONG BufferCapacity,
    _Out_ ULONG* BytesReturned
)
{
    PCTRL_SYNC_COMMAND_BUFFER commandBuffer;
    ULONG ioctlBufferSize;
    NTSTATUS status;

    if (Context == NULL || Context->MiniportHandle == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (BufferCapacity > MAXULONG - sizeof(SRB_IO_CONTROL)) {
        return STATUS_INVALID_PARAMETER;
    }

    ioctlBufferSize = sizeof(SRB_IO_CONTROL) + BufferCapacity;
    commandBuffer = NULL;
    status = ControlTransportRuntimeAcquireSyncCommandBuffer(Context, ioctlBufferSize, &commandBuffer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = ControlSendPreparedMiniportBuffer(
        Context->MiniportHandle,
        commandBuffer->EventHandle,
        Buffer,
        InputLength,
        BufferCapacity,
        commandBuffer->IoctlBuffer,
        commandBuffer->IoctlBufferSize,
        BytesReturned);

    ControlTransportRuntimeReleaseSyncCommandBuffer(commandBuffer);
    return status;
}

static
NTSTATUS
ControlTryReservePendingEventSlot(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ UINT32 TargetId,
    _In_ PCTRL_ASYNC_SLOT_REQUEST SlotRequest
)
{
    NTSTATUS status;

    if (Context == NULL ||
        SlotRequest == NULL ||
        Context->PendingEventSlotLock == NULL ||
        TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    status = STATUS_SUCCESS;
    WdfSpinLockAcquire(Context->PendingEventSlotLock);
    if (Context->PendingEventSlots[TargetId] != NULL) {
        status = STATUS_DEVICE_BUSY;
    } else {
        Context->PendingEventSlots[TargetId] = SlotRequest;
    }
    WdfSpinLockRelease(Context->PendingEventSlotLock);

    return status;
}

/* Slot commands share one pool of async requests, and a pooled request is only
   handed out again while its message buffer can still carry the message, so
   every object in the pool is sized by the largest slot message instead of by
   the command that happened to create it: a write slot carries its descriptor,
   a read batch carries the largest request body of them all. */
static
ULONG
ControlSlotMessageBufferSizeMax(
    VOID
)
{
    ULONG payloadSize;

    payloadSize = (ULONG)YUMEDISK_SUBMIT_SLOT_SIZE();
    if ((ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_SIZE() > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();
    }

    if ((ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS) > payloadSize) {
        payloadSize = (ULONG)YUMEDISK_READ_BATCH_SIZE(YUMEDISK_READ_BATCH_MAX_ACKS);
    }

    return (ULONG)(YUMEDISK_MESSAGE_BASE_SIZE + payloadSize);
}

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
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG payloadSize;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_SUBMIT_SLOT submitSlot;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        SlotId == 0 ||
        (SlotType != YumeDiskSlotTypeRead && SlotType != YumeDiskSlotTypeWrite)) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadSize = (ULONG)YUMEDISK_SUBMIT_SLOT_SIZE();
    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + payloadSize;

    /* The pool object is sized by the pool's largest slot message, not by this
       command's message. */
    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandSubmitSlot;
    asyncRequest->SlotId = SlotId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = SlotType;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandSubmitSlot;
    message->Header.SessionId = SessionId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = payloadSize;

    submitSlot = (PYUMEDISK_SUBMIT_SLOT)message->Payload;
    submitSlot->Slot.SessionId = SessionId;
    submitSlot->Slot.SlotId = SlotId;
    submitSlot->Slot.SlotType = SlotType;
    submitSlot->Slot.TargetId = TargetId;
    submitSlot->Slot.KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    submitSlot->Slot.Capacity = (UINT32)DirectBufferSize;
    submitSlot->Slot.Flags = YumeDiskSlotFlagNone;

    return ControlSubmitSlotMessage(asyncRequest);
}

/* The app builds the batch body ([YUMEDISK_READ_BATCH][acks]) in its own input
   buffer and leaves KernelVa/Capacity zero, because only the proxy knows where
   the direct output buffer actually lives. Everything else travels verbatim:
   the acks name events the miniport settles, the slots are the next round. */
NTSTATUS
ControlProxyReadBatchAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 TxId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize,
    _In_ const YUMEDISK_READ_BATCH* Batch
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG payloadSize;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_READ_BATCH batch;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        Batch == NULL ||
        Batch->AckCount > YUMEDISK_READ_BATCH_MAX_ACKS ||
        Batch->SlotCount > YUMEDISK_READ_BATCH_MAX_SLOTS ||
        (Batch->SlotCount != 0 && TxId == 0ull)) {
        return STATUS_INVALID_PARAMETER;
    }

    payloadSize = (ULONG)YUMEDISK_READ_BATCH_SIZE(Batch->AckCount);
    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + payloadSize;

    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandReadBatch;
    asyncRequest->SlotId = TxId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = YumeDiskSlotTypeRead;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandReadBatch;
    message->Header.SessionId = SessionId;
    message->Header.TxId = TxId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = payloadSize;

    batch = (PYUMEDISK_READ_BATCH)message->Payload;
    RtlCopyMemory(batch, Batch, payloadSize);
    batch->KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    batch->Capacity = (UINT32)DirectBufferSize;

    return ControlSubmitSlotMessage(asyncRequest);
}

NTSTATUS
ControlProxySubmitEventSlotAsync(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ WDFREQUEST Request,
    _In_ UINT64 SessionId,
    _In_ UINT64 SlotId,
    _In_ UINT32 TargetId,
    _In_ PUCHAR DirectBuffer,
    _In_ size_t DirectBufferSize
)
{
    NTSTATUS status;
    PCTRL_ASYNC_SLOT_REQUEST asyncRequest;
    ULONG bufferSize;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_SUBMIT_EVENT_SLOT submitEventSlot;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->ControlSubmitRoutine == 0ull ||
        Context->PendingEventSlotLock == NULL ||
        Request == NULL ||
        DirectBuffer == NULL ||
        DirectBufferSize > MAXULONG ||
        DirectBufferSize < sizeof(YUMEDISK_DISK_EVENT) ||
        SlotId == 0 ||
        TargetId > YUMEDISK_MAX_USABLE_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    bufferSize = YUMEDISK_MESSAGE_BASE_SIZE + YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();

    status = ControlTransportRuntimeAcquireSlotRequest(
        Context,
        ControlSlotMessageBufferSizeMax(),
        &asyncRequest);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    asyncRequest->SessionContext = Context;
    asyncRequest->Request = Request;
    asyncRequest->Command = YumeDiskCommandSubmitEventSlot;
    asyncRequest->SlotId = SlotId;
    asyncRequest->TargetId = TargetId;
    asyncRequest->SlotType = YumeDiskSlotTypeInvalid;
    asyncRequest->DirectBuffer = DirectBuffer;
    asyncRequest->DirectBufferSize = DirectBufferSize;

    status = ControlTryReservePendingEventSlot(Context, TargetId, asyncRequest);
    if (!NT_SUCCESS(status)) {
        ControlTransportRuntimeReleaseSlotRequest(asyncRequest);
        return status;
    }

    RtlZeroMemory(asyncRequest->MessageBuffer, bufferSize);

    message = (PYUMEDISK_MESSAGE)asyncRequest->MessageBuffer;
    message->Header.Size = bufferSize;
    message->Header.Command = YumeDiskCommandSubmitEventSlot;
    message->Header.SessionId = SessionId;
    message->Header.TargetId = TargetId;
    message->Header.PayloadLength = YUMEDISK_SUBMIT_EVENT_SLOT_SIZE();

    submitEventSlot = (PYUMEDISK_SUBMIT_EVENT_SLOT)message->Payload;
    submitEventSlot->Slot.SessionId = SessionId;
    submitEventSlot->Slot.SlotId = SlotId;
    submitEventSlot->Slot.TargetId = TargetId;
    submitEventSlot->Slot.Reserved0 = 0u;
    submitEventSlot->Slot.KernelVa = (UINT64)(ULONG_PTR)DirectBuffer;
    submitEventSlot->Slot.Capacity = (UINT32)DirectBufferSize;
    submitEventSlot->Slot.Flags = YumeDiskSlotFlagNone;

    return ControlSubmitSlotMessage(asyncRequest);
}

/* Take the miniport's direct control endpoint for this session. The miniport
   hands back a routine pointer and its own context, and from then on the four
   slot commands skip the storage stack entirely: no IOCTL, no SRB, and none of
   the per-command contiguous bounce buffer the storage stack allocates for one.
   Everything else, including this attach, stays on the synchronous SRB path,
   which is what proves the miniport is alive.

   The endpoint is device-global, so an occupied one fails the attach loudly
   instead of silently sharing: that means a session leaked rather than closed. */
NTSTATUS
ControlAttachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    UCHAR buffer[YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CONTROL_ENDPOINT)];
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    ULONG bytesReturned;
    NTSTATUS status;

    if (Context == NULL || Context->MiniportHandle == NULL || Context->SessionId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(buffer, sizeof(buffer));
    message = (PYUMEDISK_MESSAGE)buffer;
    message->Header.Size = sizeof(buffer);
    message->Header.Command = YumeDiskCommandAttachControl;
    message->Header.SessionId = Context->SessionId;
    message->Header.PayloadLength = sizeof(YUMEDISK_CONTROL_ENDPOINT);

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
    endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);
    endpoint->CompletionRoutine = (UINT64)(ULONG_PTR)ControlCompleteDirectSlot;
    endpoint->MiniportContext = 0ull;
    endpoint->SubmitRoutine = 0ull;
    endpoint->DetachRoutine = 0ull;

    bytesReturned = 0;
    status = ControlSendMiniportBuffer(
        Context->MiniportHandle,
        buffer,
        sizeof(buffer),
        sizeof(buffer),
        &bytesReturned);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (bytesReturned < sizeof(buffer) ||
        endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION ||
        endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT) ||
        endpoint->SubmitRoutine == 0ull ||
        endpoint->MiniportContext == 0ull) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Context->ControlMiniportContext = endpoint->MiniportContext;
    Context->ControlSubmitRoutine = endpoint->SubmitRoutine;
    return STATUS_SUCCESS;
}

/* Drop the endpoint before the handle goes away. The session teardown has
   already completed every slot the miniport was holding, so the routine pointer
   can be dropped without waiting for anything. */
VOID
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    UCHAR buffer[YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CONTROL_ENDPOINT)];
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    ULONG bytesReturned;

    if (Context == NULL) {
        return;
    }

    /* Only a session that took the endpoint may give it back; a session whose
       attach failed must not clear the endpoint the failure reported as
       occupied. */
    if (Context->ControlSubmitRoutine != 0ull &&
        Context->MiniportHandle != NULL &&
        Context->SessionId != 0) {
        RtlZeroMemory(buffer, sizeof(buffer));
        message = (PYUMEDISK_MESSAGE)buffer;
        message->Header.Size = sizeof(buffer);
        message->Header.Command = YumeDiskCommandDetachControl;
        message->Header.SessionId = Context->SessionId;
        message->Header.PayloadLength = sizeof(YUMEDISK_CONTROL_ENDPOINT);

        endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
        endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
        endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);

        bytesReturned = 0;
        (VOID)ControlSendMiniportBuffer(
            Context->MiniportHandle,
            buffer,
            sizeof(buffer),
            sizeof(buffer),
            &bytesReturned);
    }

    Context->ControlSubmitRoutine = 0ull;
    Context->ControlMiniportContext = 0ull;
}

VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context
)
{
    HANDLE handle;
    PFILE_OBJECT fileObject;

    if (Context == NULL) {
        return;
    }

    ControlDetachMiniportEndpoint(Context);

    handle = Context->MiniportHandle;
    fileObject = Context->MiniportFileObject;
    Context->MiniportHandle = NULL;
    Context->MiniportFileObject = NULL;
    Context->MiniportDeviceObject = NULL;

    if (handle != NULL) {
        ZwClose(handle);
    }
    if (fileObject != NULL) {
        ObDereferenceObject(fileObject);
    }
}

VOID
ControlSendSessionCleanup(
    _In_ PCTRL_FILE_CONTEXT Context
)
{
    UCHAR buffer[YUMEDISK_MESSAGE_BASE_SIZE];
    PYUMEDISK_MESSAGE message;
    ULONG bytesReturned;

    if (Context == NULL || Context->MiniportHandle == NULL || Context->SessionId == 0) {
        return;
    }

    RtlZeroMemory(buffer, sizeof(buffer));
    message = (PYUMEDISK_MESSAGE)buffer;
    message->Header.Size = sizeof(buffer);
    message->Header.Command = YumeDiskCommandRemoveAllDisks;
    message->Header.SessionId = Context->SessionId;
    message->Header.Flags = YUMEDISK_SESSION_CLOSE_FLAG;

    (VOID)ControlSendMiniportBuffer(Context->MiniportHandle, buffer, sizeof(buffer), sizeof(buffer), &bytesReturned);
}
