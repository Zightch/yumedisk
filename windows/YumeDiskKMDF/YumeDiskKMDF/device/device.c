/*++
    device/device.c - control device creation, file lifecycle and cleanup.

    One application session at a time, enforced by an explicit reservation in
    EvtFileCreate (the device itself is not DO_EXCLUSIVE: the SCSI child's
    start report opens it from kernel mode). The bus child list lives on this
    device; the session (one per file object) owns the disk table and the
    event channel.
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

    /*
     * 不能用 DO_EXCLUSIVE：内核侧的启动上报要临时打开这个设备，exclusive
     * 会和应用的会话句柄互斥。单应用会话改在 EvtFileCreate 里显式预约。
     */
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
    context->StartWorkItem = NULL;
    context->BusStarted = FALSE;
    context->SessionReserved = FALSE;
    context->DiskNotification = NULL;

    KeInitializeSpinLock(&context->Lock);
    KeInitializeEvent(&context->BusStartedEvent, NotificationEvent, FALSE);

    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_YUMEDISK_CONTROL,
                                            NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 内核上报通道：子适配器用它找到总线，不建立会话。 */
    status = WdfDeviceCreateDeviceInterface(device,
                                            &GUID_YUMEDISK_BUS,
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
    PCONTROL_DEVICE deviceContext;
    PCONTROL_SESSION session;
    KIRQL oldIrql;
    BOOLEAN reserved = FALSE;
    NTSTATUS status;

    /*
     * 内核打开只用于子适配器的启动上报：不给文件对象建会话，也不占应用
     * 会话名额。设备因此不能设 DO_EXCLUSIVE（见 ControlDeviceCreate）。
     */
    if (WdfRequestGetRequestorMode(Request) == KernelMode) {
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }

    deviceContext = ControlGetDeviceContext(Device);

    KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
    if ((deviceContext->Session == NULL) && !deviceContext->SessionReserved) {
        deviceContext->SessionReserved = TRUE;
        reserved = TRUE;
    }
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);

    if (!reserved) {
        /* 保持原来的"单应用会话"语义。 */
        WdfRequestComplete(Request, STATUS_SHARING_VIOLATION);
        return;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_SESSION);

    status = WdfObjectAllocateContext(FileObject, &attributes, &session);
    if (!NT_SUCCESS(status)) {
        KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
        deviceContext->SessionReserved = FALSE;
        KeReleaseSpinLock(&deviceContext->Lock, oldIrql);
        WdfRequestComplete(Request, status);
        return;
    }

    status = ControlSessionOpen(session, Device, FileObject);

    KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
    deviceContext->SessionReserved = FALSE;
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);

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
     * The finalize items are children of this file object. ControlSessionClose
     * waits for every control transaction first, so an item that was waiting
     * for its turn has already returned; flushing here only waits for the one
     * in flight.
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
     * PASSIVE unregister already ran in EvtDeviceReleaseHardware; this is an
     * idempotent safety net for a device torn down through another path.
     */
    if ((device->DiskNotification != NULL) &&
        (KeGetCurrentIrql() == PASSIVE_LEVEL)) {
        ControlBusUnregisterDiskNotifications(device);
    }
}
