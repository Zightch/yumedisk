/*++
    device/device.c - control device, interface, queue and file callbacks.

    The device is exclusive (one file object at a time) and runs every
    callback at PASSIVE. The PnP disk-interface notification is registered as
    part of device creation: if it cannot be registered the device is not
    created, so the friendly-name capability is never silently missing.
--*/

#include "../core/defs.h"
#include "../control/file.h"
#include "../control/ioctl.h"
#include "device.h"
#include "friendly_name.h"

static
VOID
ControlEvtDeviceCleanup(
    _In_ WDFOBJECT Object)
{
    PCTRL_DEVICE device;

    device = ControlGetDeviceContext(Object);
    ControlFriendlyNameUnregister(device);
}

NTSTATUS
ControlEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDFDEVICE device;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    PCTRL_DEVICE context;
    ULONG index;
    NTSTATUS status;

    WdfDeviceInitSetExclusive(DeviceInit, TRUE);

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig,
                               ControlEvtFileCreate,
                               ControlEvtFileCleanup,
                               ControlEvtFileClose);
    WdfDeviceInitSetFileObjectConfig(DeviceInit,
                                     &fileConfig,
                                     WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CTRL_DEVICE);
    attributes.EvtCleanupCallback = ControlEvtDeviceCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    context = ControlGetDeviceContext(device);
    context->Device = device;
    context->DriverObject = WdfDriverWdmGetDriverObject(Driver);
    context->NotificationEntry = NULL;

    for (index = 0; index < YUMEDISK_MAX_TARGETS; index++) {
        KeInitializeSpinLock(&context->Targets[index].Lock);
        context->Targets[index].EventRequest = NULL;
        context->Targets[index].EventSlotId = 0;
        context->Targets[index].NamePending = FALSE;
    }

    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_YUMEDISK_CONTROL,
                                            NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = ControlEvtIoDeviceControl;

    status = WdfIoQueueCreate(device,
                              &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = ControlFriendlyNameRegister(context);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

BOOLEAN
ControlTargetReserveEventSlot(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;
    BOOLEAN reserved = FALSE;

    if (TargetId >= YUMEDISK_MAX_TARGETS) {
        return FALSE;
    }

    KeAcquireSpinLock(&Device->Targets[TargetId].Lock, &oldIrql);
    if (Device->Targets[TargetId].EventRequest == NULL) {
        Device->Targets[TargetId].EventRequest = Request;
        reserved = TRUE;
    }
    KeReleaseSpinLock(&Device->Targets[TargetId].Lock, oldIrql);

    return reserved;
}

VOID
ControlTargetReleaseEventSlot(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ WDFREQUEST Request)
{
    KIRQL oldIrql;

    if (TargetId >= YUMEDISK_MAX_TARGETS) {
        return;
    }

    KeAcquireSpinLock(&Device->Targets[TargetId].Lock, &oldIrql);
    if (Device->Targets[TargetId].EventRequest == Request) {
        Device->Targets[TargetId].EventRequest = NULL;
        Device->Targets[TargetId].EventSlotId = 0;
    }
    KeReleaseSpinLock(&Device->Targets[TargetId].Lock, oldIrql);
}
