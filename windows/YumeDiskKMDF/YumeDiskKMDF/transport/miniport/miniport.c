#include "miniport.h"

#include <ntddscsi.h>

#include "..\..\core\memory.h"
#include "..\runtime.h"
#include "..\slot\slot.h"
#include "..\..\session\close\fault.h"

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

/* 非关闭路径的单次等待上限，与 SRB 自己的超时一致。 */
#define CTRL_MINIPORT_SEND_TIMEOUT_MS ((ULONG)YUMEDISK_MINIPORT_TIMEOUT_SEC * 1000u)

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
    _In_ ULONG TimeoutMs,
    _Out_ PIO_STATUS_BLOCK IoStatus,
    _Out_ ULONG* BytesReturned
)
{
    PSRB_IO_CONTROL srbIoControl;
    NTSTATUS status;
    ULONG transferLength;
    PYUMEDISK_MESSAGE message;

    *BytesReturned = 0;

    if (Handle == NULL ||
        EventHandle == NULL ||
        Buffer == NULL ||
        IoctlBuffer == NULL ||
        IoStatus == NULL ||
        BufferCapacity < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        BufferCapacity > MAXULONG - sizeof(SRB_IO_CONTROL) ||
        IoctlBufferSize < sizeof(SRB_IO_CONTROL) + BufferCapacity ||
        InputLength < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE ||
        InputLength > BufferCapacity) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(IoctlBuffer, IoctlBufferSize);
    RtlZeroMemory(IoStatus, sizeof(*IoStatus));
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
        IoStatus,
        IOCTL_SCSI_MINIPORT,
        IoctlBuffer,
        IoctlBufferSize,
        IoctlBuffer,
        IoctlBufferSize);
    if (status == STATUS_PENDING) {
        LARGE_INTEGER timeout;
        PLARGE_INTEGER timeoutPtr;

        if (TimeoutMs == CTRL_WAIT_INFINITE_MS) {
            timeoutPtr = NULL;
        } else {
            if (TimeoutMs == 0) {
                timeout.QuadPart = 0;
            } else {
                timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000ll);
            }
            timeoutPtr = &timeout;
        }
        status = ZwWaitForSingleObject(EventHandle, FALSE, timeoutPtr);
        if (NT_SUCCESS(status)) {
            status = IoStatus->Status;
        }
    } else if (NT_SUCCESS(status)) {
        status = IoStatus->Status;
    }

    if (NT_SUCCESS(status)) {
        if (IoStatus->Information < sizeof(SRB_IO_CONTROL) + YUMEDISK_MESSAGE_BASE_SIZE) {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        } else {
            transferLength = (ULONG)min(
                (ULONG_PTR)(IoStatus->Information - sizeof(SRB_IO_CONTROL)),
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
    _In_ ULONG TimeoutMs,
    _Out_ ULONG* BytesReturned
)
{
    ULONG ioctlBufferSize;
    PUCHAR ioctlBuffer;
    PIO_STATUS_BLOCK statusBlock;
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

    /* 用池内存而不是栈：这条 IRP 可能挂起，超时返回后 I/O manager 仍会在完成时
       写入 IO_STATUS_BLOCK。 */
    statusBlock = (PIO_STATUS_BLOCK)ControlAlloc(sizeof(*statusBlock));
    if (statusBlock == NULL) {
        ControlFree(ioctlBuffer);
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
        ControlFree(statusBlock);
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
        TimeoutMs,
        statusBlock,
        BytesReturned);

    ZwClose(eventHandle);
    if (status == STATUS_TIMEOUT) {
        /* IRP 可能还在写 ioctlBuffer 和 statusBlock：两者都不释放。事件对象由
           IRP 持有引用，关闭句柄不会提前回收。 */
        return STATUS_TIMEOUT;
    }
    ControlFree(statusBlock);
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
        CTRL_MINIPORT_SEND_TIMEOUT_MS,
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
        IO_STATUS_BLOCK createStatus;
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
            &createStatus,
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
        CTRL_MINIPORT_SEND_TIMEOUT_MS,
        &commandBuffer->IoStatus,
        BytesReturned);

    if (status == STATUS_TIMEOUT) {
        /* 挂起的 IRP 仍可能写入池里的 IoctlBuffer 和 IoStatus，不能把对象
           还给池；Abandon 会连同对象一起保留。 */
        ControlTransportRuntimeAbandonSyncCommandBuffer(commandBuffer);
    } else {
        ControlTransportRuntimeReleaseSyncCommandBuffer(commandBuffer);
    }
    return status;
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
        CTRL_MINIPORT_SEND_TIMEOUT_MS,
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

/* 把控制端点还给 miniport。TimeoutMs 是 detach 可用的剩余关闭预算；超时
   返回 STATUS_TIMEOUT，调用方必须放弃句柄，不能在挂起 IRP 上关闭它。 */
NTSTATUS
ControlDetachMiniportEndpoint(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
)
{
    UCHAR buffer[YUMEDISK_MESSAGE_BASE_SIZE + sizeof(YUMEDISK_CONTROL_ENDPOINT)];
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    ULONG bytesReturned;
    NTSTATUS status;

    if (Context == NULL) {
        return STATUS_SUCCESS;
    }

    status = STATUS_SUCCESS;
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
        status = ControlSendMiniportBuffer(
            Context->MiniportHandle,
            buffer,
            sizeof(buffer),
            sizeof(buffer),
            TimeoutMs,
            &bytesReturned);
    }

    Context->ControlSubmitRoutine = 0ull;
    Context->ControlMiniportContext = 0ull;
    return status;
}

VOID
ControlCloseMiniportHandle(
    _Inout_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
)
{
    HANDLE handle;
    PFILE_OBJECT fileObject;
    NTSTATUS detachStatus;

    if (Context == NULL) {
        return;
    }

    detachStatus = ControlDetachMiniportEndpoint(Context, TimeoutMs);
    if (detachStatus == STATUS_TIMEOUT) {
        /* Debug: detach did not return inside the detection window. Release:
           TimeoutMs is infinite and this branch is unreachable unless the
           miniport stopped answering, which is the documented hard hang. */
        ControlCloseFaultRecord(
            Context,
            CtrlCloseFaultTimeout,
            CtrlCloseStageDetachHandle,
            detachStatus,
            0);
    }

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

typedef struct _CTRL_CLOSE_MESSAGE {
    KEVENT DoneEvent;
    IO_STATUS_BLOCK IoStatus;
    PUCHAR Buffer;
} CTRL_CLOSE_MESSAGE, *PCTRL_CLOSE_MESSAGE;

NTSTATUS
ControlSendSessionCleanupBounded(
    _In_ PCTRL_FILE_CONTEXT Context,
    _In_ ULONG TimeoutMs
)
{
    PCTRL_CLOSE_MESSAGE message;
    PSRB_IO_CONTROL srbIoControl;
    PYUMEDISK_MESSAGE cleanup;
    PIRP irp;
    LARGE_INTEGER timeout;
    NTSTATUS waitStatus;
    NTSTATUS status;
    ULONG bufferSize;

    if (Context == NULL ||
        Context->MiniportHandle == NULL ||
        Context->MiniportDeviceObject == NULL ||
        Context->SessionId == 0) {
        return STATUS_DEVICE_NOT_READY;
    }

    bufferSize = (ULONG)(sizeof(SRB_IO_CONTROL) + YUMEDISK_MESSAGE_BASE_SIZE);
    message = (PCTRL_CLOSE_MESSAGE)ControlAlloc(sizeof(*message) + bufferSize);
    if (message == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(message, sizeof(*message) + bufferSize);
    KeInitializeEvent(&message->DoneEvent, NotificationEvent, FALSE);
    message->Buffer = (PUCHAR)(message + 1);

    srbIoControl = (PSRB_IO_CONTROL)message->Buffer;
    srbIoControl->HeaderLength = sizeof(SRB_IO_CONTROL);
    srbIoControl->Timeout = YUMEDISK_MINIPORT_TIMEOUT_SEC;
    srbIoControl->ControlCode = YUMEDISK_MINIPORT_CONTROL_CODE;
    srbIoControl->Length = YUMEDISK_MESSAGE_BASE_SIZE;
    RtlCopyMemory(
        srbIoControl->Signature,
        YUMEDISK_MINIPORT_SIGNATURE,
        sizeof(srbIoControl->Signature));

    cleanup = (PYUMEDISK_MESSAGE)(srbIoControl + 1);
    cleanup->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE;
    cleanup->Header.Command = YumeDiskCommandRemoveAllDisks;
    cleanup->Header.SessionId = Context->SessionId;
    cleanup->Header.Flags = YUMEDISK_SESSION_CLOSE_FLAG;

    /* 标准生命周期：不注册完成例程，不自己释放 IRP。I/O manager 在 IRP 完成时
       写 message->IoStatus、signal DoneEvent 并释放 IRP。 */
    irp = IoBuildDeviceIoControlRequest(
        IOCTL_SCSI_MINIPORT,
        Context->MiniportDeviceObject,
        message->Buffer,
        bufferSize,
        message->Buffer,
        bufferSize,
        FALSE,
        &message->DoneEvent,
        &message->IoStatus);
    if (irp == NULL) {
        ControlFree(message);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    (VOID)IoCallDriver(Context->MiniportDeviceObject, irp);

    if (TimeoutMs == CTRL_WAIT_INFINITE_MS) {
        waitStatus = KeWaitForSingleObject(
            &message->DoneEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
    } else {
        if (TimeoutMs == 0) {
            timeout.QuadPart = 0;
        } else {
            timeout.QuadPart = -((LONGLONG)TimeoutMs * 10000ll);
        }
        waitStatus = KeWaitForSingleObject(
            &message->DoneEvent,
            Executive,
            KernelMode,
            FALSE,
            &timeout);
    }
    if (waitStatus == STATUS_TIMEOUT) {
        /* IRP 可能仍会完成并写入这块内存：这里不释放。debug 调用方随后
           bugcheck；release 使用无限等待，不会走到这里。 */
        return STATUS_TIMEOUT;
    }

    status = message->IoStatus.Status;
    if (NT_SUCCESS(status)) {
        /* miniport 把命令结果写在 SRB_IO_CONTROL.ReturnCode，SRB 状态仍可能是
           SUCCESS。BUSY 必须从这里读出来，否则关闭 owner 会把 BUSY 当成
           清扫成功继续拆句柄。 */
        if (message->IoStatus.Information <
            (ULONG_PTR)(sizeof(SRB_IO_CONTROL) + YUMEDISK_MESSAGE_BASE_SIZE)) {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        } else {
            PSRB_IO_CONTROL completed = (PSRB_IO_CONTROL)message->Buffer;
            status = (NTSTATUS)completed->ReturnCode;
        }
    }
    ControlFree(message);
    return status;
}
