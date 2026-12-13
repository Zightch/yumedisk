/*++
    transport/miniport.c - synchronous IOCTL_SCSI_MINIPORT transport to one
    child adapter.

    The adapter device object arrives with the child's own start report
    (IOCTL_YUMEDISK_ADAPTER_STATE); the bus never enumerates storport
    interfaces and never polls for one. All commands below are per disk.
--*/

#include "../core/defs.h"
#include "../core/memory.h"
#include "../control/message.h"
#include "../session/session.h"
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
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }

    /* IoBuildDeviceIoControlRequest 的 IRP 由 I/O 管理器完成并释放。 */
    return status;
}

NTSTATUS
ControlMiniportSend(
    _In_ PCONTROL_DISK Disk,
    _Inout_ PVOID Buffer,
    _In_ ULONG MessageSize)
{
    PDEVICE_OBJECT deviceObject = NULL;
    KIRQL oldIrql;
    NTSTATUS status;

    /*
     * Take a call-period reference. The row's own reference is dropped by
     * ControlMiniportClose under the session lock; without this, a cleanup
     * that drops the last reference while an IOCTL is in flight would free
     * the storport FDO under IoCallDriver.
     */
    if (Disk->Session != NULL) {
        KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
        deviceObject = Disk->MiniportDeviceObject;
        if (deviceObject != NULL) {
            ObReferenceObject(deviceObject);
        }
        KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
    } else {
        deviceObject = Disk->MiniportDeviceObject;
        if (deviceObject != NULL) {
            ObReferenceObject(deviceObject);
        }
    }

    if (deviceObject == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    status = ControlMiniportIssue(deviceObject, Buffer, MessageSize);
    ObDereferenceObject(deviceObject);
    return status;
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
    _In_ ULONGLONG SessionId,
    _In_ ULONG64 Generation)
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
                BOOLEAN owned;

                /*
                 * The attach IOCTL can outlive this create transaction: an
                 * external removal may have settled the child and released the
                 * row while it was in flight. Check and install in one critical
                 * section so a stale attach cannot revive the endpoint.
                 */
                if (Disk->Session != NULL) {
                    KeAcquireSpinLock(&Disk->Session->Lock, &oldIrql);
                }
                owned = (Disk->Generation == Generation) &&
                        (Disk->Phase == ControlDiskConfiguring) &&
                        !Disk->ChildGone &&
                        (Disk->Session != NULL) &&
                        (Disk->Session->State == ControlSessionActive);
                if (owned) {
                    Disk->SubmitRoutine = endpoint->SubmitRoutine;
                    Disk->MiniportContext = endpoint->MiniportContext;
                    Disk->EndpointAttached = TRUE;
                }
                if (Disk->Session != NULL) {
                    KeReleaseSpinLock(&Disk->Session->Lock, oldIrql);
                }

                if (!owned) {
                    NTSTATUS rollback;
                    KIRQL rollbackIrql = PASSIVE_LEVEL;
                    BOOLEAN stillOwned;

                    /*
                     * A row that no longer belongs to this transaction may
                     * already carry a newer create's endpoint. Never detach
                     * that one; the stale attach's own endpoint is dropped by
                     * the miniport's per-session bookkeeping.
                     */
                    if (Disk->Session != NULL) {
                        KeAcquireSpinLock(&Disk->Session->Lock,
                                          &rollbackIrql);
                    }
                    stillOwned = (Disk->Generation == Generation) &&
                                 (Generation != 0);
                    if (Disk->Session != NULL) {
                        KeReleaseSpinLock(&Disk->Session->Lock,
                                          rollbackIrql);
                    }

                    status = STATUS_DEVICE_NOT_READY;
                    if (stillOwned) {
                        rollback = ControlMiniportSendDetach(Disk, SessionId);
                        UNREFERENCED_PARAMETER(rollback);
                    }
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
