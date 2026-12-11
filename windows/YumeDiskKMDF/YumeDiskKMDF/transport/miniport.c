/*++
    transport/miniport.c - storport interface discovery and synchronous
    IOCTL_SCSI_MINIPORT transport.

    Discovery is per child: the KMDF enumerates GUID_DEVINTERFACE_STORAGEPORT
    and keeps the interface whose DevicePropertyPhysicalDeviceObject is the
    child PDO it reported. No adapter is chosen globally and no adapter is
    required before the first disk exists.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../control/message.h"
#include "../session/session.h"
#include "miniport.h"

#include <ntddscsi.h>

NTSYSAPI
PDEVICE_OBJECT
NTAPI
IoGetDeviceAttachmentBaseRef(
    _In_ PDEVICE_OBJECT DeviceObject);

/* {2accfe60-c130-11d2-b082-00a0c91efb8b} GUID_DEVINTERFACE_STORAGEPORT */
static const GUID CONTROL_GUID_STORAGEPORT = {
    0x2accfe60, 0xc130, 0x11d2, { 0xb0, 0x82, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b }
};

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
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }

    return status;
}

NTSTATUS
ControlMiniportSend(
    _In_ PCONTROL_DISK Disk,
    _Inout_ PVOID Buffer,
    _In_ ULONG MessageSize)
{
    return ControlMiniportIssue(Disk->MiniportDeviceObject,
                                Buffer,
                                MessageSize);
}

NTSTATUS
ControlMiniportCall(
    _In_ PCONTROL_DISK Disk,
    _Inout_ PVOID Buffer,
    _In_ ULONG MessageSize)
{
    PSRB_IO_CONTROL control;
    PYUMEDISK_MESSAGE message;
    NTSTATUS status;

    status = ControlMiniportSend(Disk, Buffer, MessageSize);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    control = (PSRB_IO_CONTROL)Buffer;
    message = ControlMessageAt(Buffer);

    if ((control->Length < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE) ||
        (control->Length > MessageSize) ||
        (message->Header.Size < (ULONG)YUMEDISK_MESSAGE_BASE_SIZE)) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    if (!NT_SUCCESS((NTSTATUS)control->ReturnCode)) {
        return (NTSTATUS)control->ReturnCode;
    }
    if (!NT_SUCCESS((NTSTATUS)message->Header.Status)) {
        return (NTSTATUS)message->Header.Status;
    }

    return STATUS_SUCCESS;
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

    buffer = ControlMessageAllocate(60);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message, 60, YumeDiskCommandQueryScsiInfo, 0, 0, 0);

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

    ControlMessageFree(buffer);
    return status;
}

static
BOOLEAN
ControlMiniportPdoMatches(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PDEVICE_OBJECT ChildPdo)
{
    PDEVICE_OBJECT base;
    BOOLEAN match;

    base = IoGetDeviceAttachmentBaseRef(DeviceObject);
    if (base == NULL) {
        return FALSE;
    }

    match = (base == ChildPdo);
    ObDereferenceObject(base);
    return match;
}

NTSTATUS
ControlMiniportOpenForPdo(
    _In_ PDEVICE_OBJECT ChildPdo,
    _Out_ PDEVICE_OBJECT *DeviceObject)
{
    PWSTR links = NULL;
    PWSTR current;
    NTSTATUS status;
    NTSTATUS listStatus;
    BOOLEAN versionMismatch = FALSE;

    *DeviceObject = NULL;

    if (ChildPdo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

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

        if (!ControlMiniportPdoMatches(deviceObject, ChildPdo)) {
            ObDereferenceObject(fileObject);
            continue;
        }

        status = ControlMiniportQuery(deviceObject, &signatureMatch, &versionMatch);
        if (NT_SUCCESS(status) && signatureMatch && versionMatch) {
            /*
             * Keep only a device object reference. A held file object is a
             * PnP removal veto: with one open, an external remove of the
             * adapter is deferred to the next boot and the child cleanup -
             * which is what tells the application - never runs.
             */
            ObReferenceObject(deviceObject);
            ObDereferenceObject(fileObject);
            *DeviceObject = deviceObject;
            ExFreePool(links);
            return STATUS_SUCCESS;
        }

        if (signatureMatch && !versionMatch) {
            versionMismatch = TRUE;
        }

        ObDereferenceObject(fileObject);
    }

    ExFreePool(links);

    return versionMismatch ? STATUS_REVISION_MISMATCH : STATUS_NOT_FOUND;
}

VOID
ControlMiniportClose(
    _In_ PCONTROL_DISK Disk)
{
    PDEVICE_OBJECT deviceObject = NULL;
    KIRQL oldIrql;

    /*
     * The child cleanup callback may race this path on an external removal;
     * the reference is taken out of the row exactly once under the session
     * lock, so it can never be dereferenced twice.
     */
    if (Disk->Session != NULL) {
        KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
        deviceObject = Disk->MiniportDeviceObject;
        Disk->MiniportDeviceObject = NULL;
        KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
    } else {
        deviceObject = Disk->MiniportDeviceObject;
        Disk->MiniportDeviceObject = NULL;
    }

    if (deviceObject != NULL) {
        ObDereferenceObject(deviceObject);
    }
}

static
NTSTATUS
ControlMiniportSendDetach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    NTSTATUS status;

    buffer = ControlMessageAllocate(88);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       88,
                       YumeDiskCommandDetachControl,
                       SessionId,
                       0,
                       (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT));

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
    endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);

    status = ControlMiniportCall(Disk, buffer, 88);
    if (NT_SUCCESS(status)) {
        if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
            (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
            (endpoint->SubmitRoutine != 0)) {
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        } else {
            KIRQL oldIrql = PASSIVE_LEVEL;

            if (Disk->Session != NULL) {
                KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
            }
            Disk->SubmitRoutine = 0;
            Disk->MiniportContext = 0;
            Disk->EndpointAttached = FALSE;
            if (Disk->Session != NULL) {
                KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
            }
        }
    }

    ControlMessageFree(buffer);
    return status;
}

NTSTATUS
ControlMiniportAttach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId)
{
    PVOID buffer;
    PYUMEDISK_MESSAGE message;
    PYUMEDISK_CONTROL_ENDPOINT endpoint;
    NTSTATUS status;

    buffer = ControlMessageAllocate(88);
    if (buffer == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    message = ControlMessageAt(buffer);
    ControlMessageInit(message,
                       88,
                       YumeDiskCommandAttachControl,
                       SessionId,
                       0,
                       (ULONG)sizeof(YUMEDISK_CONTROL_ENDPOINT));

    endpoint = (PYUMEDISK_CONTROL_ENDPOINT)message->Payload;
    endpoint->Version = YUMEDISK_CONTROL_ENDPOINT_VERSION;
    endpoint->Size = sizeof(YUMEDISK_CONTROL_ENDPOINT);
    endpoint->CompletionRoutine = (UINT64)(ULONG_PTR)&ControlSlotComplete;
    endpoint->MiniportContext = 0;
    endpoint->SubmitRoutine = 0;
    endpoint->DetachRoutine = 0;

    status = ControlMiniportSend(Disk, buffer, 88);
    if (NT_SUCCESS(status)) {
        status = (NTSTATUS)((PSRB_IO_CONTROL)buffer)->ReturnCode;
        if (NT_SUCCESS(status)) {
            if ((endpoint->Version != YUMEDISK_CONTROL_ENDPOINT_VERSION) ||
                (endpoint->Size != sizeof(YUMEDISK_CONTROL_ENDPOINT)) ||
                (endpoint->SubmitRoutine == 0) ||
                (endpoint->MiniportContext == 0)) {
                NTSTATUS rollback;

                status = STATUS_DEVICE_PROTOCOL_ERROR;
                rollback = ControlMiniportSendDetach(Disk, SessionId);
                UNREFERENCED_PARAMETER(rollback);
            } else {
                KIRQL oldIrql = PASSIVE_LEVEL;

                if (Disk->Session != NULL) {
                    KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
                }
                Disk->SubmitRoutine = endpoint->SubmitRoutine;
                Disk->MiniportContext = endpoint->MiniportContext;
                Disk->EndpointAttached = TRUE;
                if (Disk->Session != NULL) {
                    KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
                }
            }
        }
    }

    ControlMessageFree(buffer);
    return status;
}

NTSTATUS
ControlMiniportDetach(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONGLONG SessionId)
{
    if (!Disk->EndpointAttached) {
        return STATUS_SUCCESS;
    }

    return ControlMiniportSendDetach(Disk, SessionId);
}
