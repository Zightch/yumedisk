/*++
    device/device.c - control device creation, file lifecycle and cleanup.

    The device is exclusive: one control session at a time. The bus child
    list lives on this device; the session (one per file object) owns the
    disk table and the event channel.
--*/

#include "../bus/bus.h"
#include "../control/ioctl.h"
#include "../core/defs.h"
#include "../session/session.h"
#include "device.h"

NTSTATUS
ControlDeviceCreate(
    _In_ PWDFDEVICE_INIT DeviceInit,
    _Out_ WDFDEVICE *Device)
{
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    PCONTROL_DEVICE context;
    WDFDEVICE device;
    NTSTATUS status;

    *Device = NULL;

    WdfDeviceInitSetExclusive(DeviceInit, TRUE);

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig,
                               ControlEvtFileCreate,
                               ControlEvtFileCleanup,
                               ControlEvtFileClose);
    WdfDeviceInitSetFileObjectConfig(DeviceInit,
                                     &fileConfig,
                                     WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_DEVICE);
    attributes.EvtCleanupCallback = ControlEvtDeviceCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    context = ControlGetDeviceContext(device);
    context->Device = device;
    context->ChildList = NULL;
    context->Session = NULL;
    context->ChildrenAlive = 0;
    context->StartTimer = NULL;
    context->StartWorkItem = NULL;
    context->BusStarted = FALSE;
    context->Shutdown = FALSE;

    KeInitializeSpinLock(&context->Lock);
    KeInitializeEvent(&context->ChildrenEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&context->BusStartedEvent, NotificationEvent, FALSE);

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

    status = ControlBusInitialize(context);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    *Device = device;
    return STATUS_SUCCESS;
}

VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    PCONTROL_SESSION session;
    NTSTATUS status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_SESSION);

    status = WdfObjectAllocateContext(FileObject, &attributes, &session);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlSessionOpen(session, Device, FileObject);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject)
{
    PCONTROL_SESSION session;
    ULONG index;

    session = ControlGetSessionContext(FileObject);
    if (session == NULL) {
        return;
    }

    /* The single close path: cold-remove every disk, wait for the children,
       cancel the application event slot and drain the transport. */
    ControlSessionClose(session);

    if (session->WatchdogTimer != NULL) {
        WdfTimerStop(session->WatchdogTimer, TRUE);
    }
    if (session->CloseWorkItem != NULL) {
        WdfWorkItemFlush(session->CloseWorkItem);
    }

    /*
     * The finalize items are children of this file object. The close released
     * the command mutex, so an item that was waiting on it has already
     * returned; flushing here only waits for the one in flight.
     */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (session->Disks[index].FinalizeWorkItem != NULL) {
            WdfWorkItemFlush(session->Disks[index].FinalizeWorkItem);
        }
    }
}

VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject)
{
    UNREFERENCED_PARAMETER(FileObject);

    /* Cleanup already completed the close path. */
}

VOID
ControlEvtDeviceCleanup(
    _In_ WDFOBJECT Object)
{
    PCONTROL_DEVICE device;

    device = ControlGetDeviceContext(Object);
    if (device == NULL) {
        return;
    }

    /*
     * Only a non-waiting stop here: this callback may run at DISPATCH. The
     * PASSIVE drain (work item flush) already ran in
     * EvtDeviceReleaseHardware.
     */
    if (device->StartTimer != NULL) {
        WdfTimerStop(device->StartTimer, FALSE);
    }
}
