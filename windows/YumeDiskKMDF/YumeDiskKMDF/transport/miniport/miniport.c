/*++
    transport/miniport/miniport.c - synchronous IOCTL_SCSI_MINIPORT transport
    and the control-endpoint handshake.

    One buffer carries the 28-byte SRB_IO_CONTROL header followed by the
    YUMEDISK_MESSAGE; the miniport answers in place. The wait has no deadline:
    the I/O manager and the port driver advance it, and the SRB Timeout is the
    platform's own budget, not a liveness check this driver relies on.
--*/

#include "../../core/defs.h"
#include "../../core/memory.h"
#include "../../session/session.h"
#include "../slot/slot.h"
#include "miniport.h"

#include <ntddscsi.h>

static
NTSTATUS
ControlMiniportIssue(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PVOID Buffer,
    _In_ ULONG MessageSize)
{
    PSRB_IO_CONTROL control = (PSRB_IO_CONTROL)Buffer;
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS status;
    ULONG transferLength;

    if ((DeviceObject == NULL) || (Buffer == NULL) ||
        (MessageSize < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE)) {
        return STATUS_INVALID_PARAMETER;
    }

    control->HeaderLength = CONTROL_IOCTL_HEADER_SIZE;
    RtlCopyMemory(control->Signature,
                  YUMEDISK_MINIPORT_SIGNATURE,
                  sizeof(YUMEDISK_MINIPORT_SIGNATURE));
    control->Timeout = YUMEDISK_MINIPORT_TIMEOUT_SEC;
    control->ControlCode = YUMEDISK_MINIPORT_CONTROL_CODE;
    control->ReturnCode = 0;
    control->Length = MessageSize;

    transferLength = CONTROL_IOCTL_HEADER_SIZE + MessageSize;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    RtlZeroMemory(&iosb, sizeof(iosb));

    irp = IoBuildDeviceIoControlRequest(IOCTL_SCSI_MINIPORT,
                                        DeviceObject,
                                        Buffer,
                                        transferLength,
                                        Buffer,
                                        transferLength,
                                        FALSE,
                                        &event,
                                        &iosb);
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = IoCallDriver(DeviceObject, irp);
    if (status == STATUS_PENDING) {
        /* The port driver completes this request; that completion is the
           only thing that advances the wait. */
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }

    return status;
}

PVOID
ControlMiniportAllocateMessage(
    _In_ ULONG MessageSize)
{
    return ControlAllocate(CONTROL_IOCTL_HEADER_SIZE + (SIZE_T)MessageSize,
                           CONTROL_TAG_MESSAGE);
}

VOID
ControlMiniportFreeMessage(
    _In_ PVOID Buffer)
{
    ControlFree(Buffer);
}

NTSTATUS
ControlMiniportSend(
    _In_ PCTRL_SESSION Session,
    _In_ PVOID Buffer,
    _In_ ULONG MessageSize)
{
    return ControlMiniportIssue(Session->Runtime.MiniportDeviceObject,
                                Buffer,
                                MessageSize);
}

static
NTSTATUS
ControlMiniportQuery(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Out_ PBOOLEAN SignatureMatch,
    _Out_ PBOOLEAN VersionMatch)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PSRB_IO_CONTROL control;
    PYUMEDISK_SCSI_INFO info;
    NTSTATUS status;

    *SignatureMatch = FALSE;
    *VersionMatch = FALSE;

    buffer = ControlMiniportAllocateMessage(60);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header.Size = 60;
    message->Header.Command = YumeDiskCommandQueryScsiInfo;
    message->Header.PayloadLength = 0;

    status = ControlMiniportIssue(DeviceObject, buffer, 60);

    control = (PSRB_IO_CONTROL)buffer;
    if (NT_SUCCESS(status) &&
        NT_SUCCESS((NTSTATUS)control->ReturnCode) &&
        (control->Length >= 60) &&
        (message->Header.Size >= 60) &&
        (message->Header.PayloadLength >= sizeof(YUMEDISK_SCSI_INFO))) {
        info = (PYUMEDISK_SCSI_INFO)message->Payload;
        if (RtlEqualMemory(info->AdapterSignature,
                           YUMEDISK_MINIPORT_SIGNATURE,
                           sizeof(YUMEDISK_MINIPORT_SIGNATURE))) {
            *SignatureMatch = TRUE;
            *VersionMatch = (info->VersionBe == YUMEDISK_COMPONENT_VERSION_BE);
        }
    }

    ControlMiniportFreeMessage(buffer);
    return status;
}

NTSTATUS
ControlMiniportOpen(
    _In_ PCTRL_SESSION Session)
{
    PWSTR links = NULL;
    PWSTR current;
    NTSTATUS status;
    NTSTATUS listStatus;
    BOOLEAN versionMismatch = FALSE;

    listStatus = IoGetDeviceInterfaces(&CONTROL_GUID_STORAGEPORT, NULL, 0, &links);
    if (!NT_SUCCESS(listStatus)) {
        return listStatus;
    }
    if (links == NULL) {
        return STATUS_NOT_FOUND;
    }

    for (current = links; *current != L'\0'; ) {
        UNICODE_STRING name;
        PFILE_OBJECT fileObject = NULL;
        PDEVICE_OBJECT deviceObject = NULL;
        BOOLEAN signatureMatch = FALSE;
        BOOLEAN versionMatch = FALSE;

        RtlInitUnicodeString(&name, current);
        current += (name.Length / sizeof(WCHAR)) + 1;

        status = IoGetDeviceObjectPointer(&name,
                                          FILE_READ_ATTRIBUTES,
                                          &fileObject,
                                          &deviceObject);
        if (!NT_SUCCESS(status)) {
            continue;
        }

        status = ControlMiniportQuery(deviceObject, &signatureMatch, &versionMatch);
        if (NT_SUCCESS(status) && signatureMatch && versionMatch) {
            Session->Runtime.MiniportFileObject = fileObject;
            Session->Runtime.MiniportDeviceObject = deviceObject;
            ExFreePool(links);
            return STATUS_SUCCESS;
        }

        if (signatureMatch && !versionMatch) {
            versionMismatch = TRUE;
        }

        ObDereferenceObject(fileObject);
    }

    ExFreePool(links);

    /* A matching signature with a different version is a revision mismatch;
       nothing answering with the signature means the miniport is absent. */
    return versionMismatch ? STATUS_REVISION_MISMATCH : STATUS_NOT_FOUND;
}

VOID
ControlMiniportClose(
    _In_ PCTRL_SESSION Session)
{
    if (Session->Runtime.MiniportFileObject != NULL) {
        ObDereferenceObject(Session->Runtime.MiniportFileObject);
        Session->Runtime.MiniportFileObject = NULL;
    }
    Session->Runtime.MiniportDeviceObject = NULL;
}

static
NTSTATUS
ControlMiniportSendDetach(
    _In_ PCTRL_SESSION Session);

NTSTATUS
ControlMiniportAttach(
    _In_ PCTRL_SESSION Session)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    PSRB_IO_CONTROL control;
    NTSTATUS status;
    KIRQL oldIrql;

    buffer = ControlMiniportAllocateMessage(88);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header.Size = 88;
    message->Header.Command = YumeDiskCommandAttachControl;
    message->Header.SessionId = ControlSessionGetId(Session);
    message->Header.PayloadLength = sizeof(YUMEDISK_CONTROL_ENDPOINT);

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
    endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);
    endpoint->CompletionRoutine = (UINT64)(ULONG_PTR)&ControlSlotComplete;
    endpoint->MiniportContext = 0;
    endpoint->SubmitRoutine = 0;
    endpoint->DetachRoutine = 0;

    status = ControlMiniportSend(Session, buffer, 88);
    if (NT_SUCCESS(status)) {
        control = (PSRB_IO_CONTROL)buffer;
        status = (NTSTATUS)control->ReturnCode;
        if (NT_SUCCESS(status)) {
            if ((control->Length < 88) ||
                (message->Header.Size < 88) ||
                (endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
                (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
                (endpoint->SubmitRoutine == 0) ||
                (endpoint->MiniportContext == 0)) {
                NTSTATUS rollback;

                status = STATUS_DEVICE_PROTOCOL_ERROR;
                /*
                 * The miniport answered success, so it has already claimed
                 * the endpoint even though the answer is unusable. Withdraw
                 * it here and unconditionally: the local EndpointAttached is
                 * still FALSE, so ControlMiniportDetach would send nothing.
                 * The rollback result is recorded, never substituted for the
                 * protocol error that sent us here.
                 */
                rollback = ControlMiniportSendDetach(Session);
                if (!NT_SUCCESS(rollback)) {
                    ControlSessionRecordDetachStatus(Session, rollback);
                }
            } else {
                KeAcquireSpinLock(&Session->Lock, &oldIrql);
                Session->SubmitRoutine = endpoint->SubmitRoutine;
                Session->MiniportContext = endpoint->MiniportContext;
                Session->EndpointAttached = TRUE;
                KeReleaseSpinLock(&Session->Lock, oldIrql);
            }
        }
    }

    ControlMiniportFreeMessage(buffer);
    return status;
}

static
NTSTATUS
ControlMiniportSendDetach(
    _In_ PCTRL_SESSION Session)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    PSRB_IO_CONTROL control;
    NTSTATUS status;
    KIRQL oldIrql;

    buffer = ControlMiniportAllocateMessage(88);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = (PYUMEDISK_MESSAGE)((PUCHAR)buffer + CONTROL_IOCTL_HEADER_SIZE);
    message->Header.Size = 88;
    message->Header.Command = YumeDiskCommandDetachControl;
    message->Header.SessionId = ControlSessionGetId(Session);
    message->Header.PayloadLength = sizeof(YUMEDISK_CONTROL_ENDPOINT);

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
    endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);

    status = ControlMiniportSend(Session, buffer, 88);
    if (NT_SUCCESS(status)) {
        control = (PSRB_IO_CONTROL)buffer;
        status = (NTSTATUS)control->ReturnCode;
        if (NT_SUCCESS(status)) {
            if ((control->Length < 88) ||
                (message->Header.Size < 88) ||
                (endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
                (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
                (endpoint->SubmitRoutine != 0)) {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
            } else {
                KeAcquireSpinLock(&Session->Lock, &oldIrql);
                Session->SubmitRoutine = 0;
                Session->MiniportContext = 0;
                Session->EndpointAttached = FALSE;
                KeReleaseSpinLock(&Session->Lock, oldIrql);
            }
        }
    }

    ControlMiniportFreeMessage(buffer);
    return status;
}

NTSTATUS
ControlMiniportDetach(
    _In_ PCTRL_SESSION Session)
{
    KIRQL oldIrql;
    BOOLEAN attached;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    attached = Session->EndpointAttached;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    if (!attached) {
        return STATUS_SUCCESS;
    }

    return ControlMiniportSendDetach(Session);
}

BOOLEAN
ControlMiniportGetEndpoint(
    _In_ PCTRL_SESSION Session,
    _Out_ PULONG64 SubmitRoutine,
    _Out_ PULONG64 MiniportContext)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&Session->Lock, &oldIrql);
    *SubmitRoutine = Session->SubmitRoutine;
    *MiniportContext = Session->MiniportContext;
    KeReleaseSpinLock(&Session->Lock, oldIrql);

    return (*SubmitRoutine != 0);
}
