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
#include "../session/session.h"
#include "device.h"

static EVT_WDF_DEVICE_FILE_CREATE ControlEvtFileCreate;
static EVT_WDF_FILE_CLEANUP ControlEvtFileCleanup;
static EVT_WDF_FILE_CLOSE ControlEvtFileClose;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP ControlEvtDeviceCleanup;

NTSTATUS
ControlDeviceCreate(_In_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES attributes;
    PCONTROL_DEVICE context;
    WDFDEVICE device;
    NTSTATUS status;

    /*
     * 不能用 DO_EXCLUSIVE：内核侧的启动上报要临时打开这个设备，exclusive
     * 会和应用的会话句柄互斥。单应用会话改在 EvtFileCreate 里显式预约。
     */
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig,
                               ControlEvtFileCreate,
                               ControlEvtFileClose,
                               ControlEvtFileCleanup);
    WdfDeviceInitSetFileObjectConfig(DeviceInit,
                                     &fileConfig,
                                     WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_BATCH_CONTEXT);
    WdfDeviceInitSetRequestAttributes(DeviceInit, &attributes);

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
    context->NextGeneration = 0;
    context->Session = NULL;
    context->Admission = ControlDeviceCreating;
    context->HardwareReady = FALSE;
    context->ChildCount = 0;
    context->DiskNotification = NULL;

    KeInitializeSpinLock(&context->Lock);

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
    /* Software-only, long-lived direct-I/O batches and the event slot must
       survive D0 exit. A power-managed queue would wait for the sleeping
       host to repost/complete them. Teardown and ACKs remain dispatchable. */
    queueConfig.PowerManaged = WdfFalse;
    queueConfig.EvtIoDeviceControl = ControlEvtIoDeviceControl;

    status = WdfIoQueueCreate(device,
                              &queueConfig,
                              WDF_NO_OBJECT_ATTRIBUTES,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return ControlBusInitialize(context);
}

/* Only a completed session drain and the last PDO cleanup can reopen the
   gate. Do not block a WDF worker waiting for PnP to release a child. */
static CONTROL_ADMISSION
ControlDeviceVacantLocked(_In_ PCONTROL_DEVICE Device)
{
    if (Device->ChildCount != 0) {
        return ControlDeviceClosing;
    }
    return Device->HardwareReady ? ControlDeviceIdle : ControlDeviceCreating;
}

VOID
ControlDeviceSetPower(_In_ PCONTROL_DEVICE Device, _In_ CONTROL_POWER_TRANSITION Power)
{
    KIRQL irql;
    KeAcquireSpinLock(&Device->Lock, &irql);
    Device->HardwareReady = Power == ControlPowerOnline;
    if (Device->Session && !Device->BusDetached) {
        ControlSessionSetPowerLocked(Device->Session, Power);
    }
    if (Device->Admission == ControlDeviceCreating || Device->Admission == ControlDeviceIdle) {
        Device->Admission = ControlDeviceVacantLocked(Device);
    }
    KeReleaseSpinLock(&Device->Lock, irql);
}

VOID
ControlDeviceReleaseChild(_In_ PCONTROL_DEVICE Device)
{
    KIRQL irql;
    KeAcquireSpinLock(&Device->Lock, &irql);
    NT_ASSERT(Device->ChildCount != 0);
    --Device->ChildCount;
    if (Device->Admission == ControlDeviceClosing && Device->Session == NULL) {
        Device->Admission = ControlDeviceVacantLocked(Device);
    }
    KeReleaseSpinLock(&Device->Lock, irql);
}

VOID
ControlDeviceFinishClose(_In_ PCONTROL_DEVICE Device)
{
    KIRQL irql;
    KeAcquireSpinLock(&Device->Lock, &irql);
    NT_ASSERT(Device->Admission == ControlDeviceClosing);
    Device->Session = NULL;
    Device->Admission = ControlDeviceVacantLocked(Device);
    KeReleaseSpinLock(&Device->Lock, irql);
}

static VOID
ControlEvtFileCreate(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request,
    _In_ WDFFILEOBJECT FileObject)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    PCONTROL_DEVICE deviceContext;
    PCONTROL_SESSION session;
    KIRQL oldIrql;
    NTSTATUS status = STATUS_SHARING_VIOLATION;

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
    if (!deviceContext->HardwareReady || deviceContext->Admission == ControlDeviceClosing) {
        status = STATUS_DEVICE_BUSY;
    } else if (deviceContext->Admission == ControlDeviceIdle) {
        deviceContext->Admission = ControlDeviceOpening;
        status = STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);

    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CONTROL_SESSION);

    status = WdfObjectAllocateContext(FileObject, &attributes, &session);
    if (NT_SUCCESS(status)) {
        status = ControlSessionOpen(session, Device, FileObject);
    }

    KeAcquireSpinLock(&deviceContext->Lock, &oldIrql);
    if (!NT_SUCCESS(status)) {
        deviceContext->Admission = ControlDeviceVacantLocked(deviceContext);
    }
    KeReleaseSpinLock(&deviceContext->Lock, oldIrql);
    WdfRequestComplete(Request, status);
}

static VOID
ControlEvtFileCleanup(
    _In_ WDFFILEOBJECT FileObject)
{
    PCONTROL_SESSION session = ControlGetSessionContext(FileObject);
    if (session != NULL) {
        /* The exiting process may still hold disk handles. Never wait here. */
        ControlSessionCleanup(session, WdfFileObjectWdmGetFileObject(FileObject));
    }
}

static VOID
ControlEvtFileClose(
    _In_ WDFFILEOBJECT FileObject)
{
    PCONTROL_SESSION session = ControlGetSessionContext(FileObject);
    ULONG index;

    if (session == NULL) {
        return;
    }

    if (session->WatchdogTimer != NULL) {
        WdfTimerStop(session->WatchdogTimer, TRUE);
    }
    if (session->CloseWorkItem != NULL) {
        WdfWorkItemFlush(session->CloseWorkItem);
    }

    /* All transactions have drained; join any queued finalize callbacks. */
    for (index = 0; index < CONTROL_MAX_DISKS; index++) {
        if (session->Disks[index].FinalizeWorkItem != NULL) {
            WdfWorkItemFlush(session->Disks[index].FinalizeWorkItem);
        }
    }
}

static VOID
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
