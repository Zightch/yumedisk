#include "device.h"

#include "friendly_name.h"

#include "..\control\file.h"
#include "..\control\ioctl.h"
#include "..\session\session.h"

static
EVT_WDF_OBJECT_CONTEXT_CLEANUP
ControlEvtDeviceCleanup;

static
VOID
ControlEvtDeviceCleanup(
    _In_ WDFOBJECT Object
)
{
    PCTRL_DEVICE_CONTEXT context;

    context = ControlGetContext((WDFDEVICE)Object);
    ControlFriendlyNameUnregister(context);
    ControlFriendlyNameCancelAll(context);
}

NTSTATUS
ControlAddDevice(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES fileAttributes;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE device;
    PCTRL_DEVICE_CONTEXT context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    /* 实验：允许第二个观察者句柄，E2 测试用。 */
    WdfDeviceInitSetExclusive(DeviceInit, FALSE);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, ControlEvtFileCreate, ControlEvtFileClose, ControlEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttributes, CTRL_FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &fileAttributes);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CTRL_DEVICE_CONTEXT);
    attributes.SynchronizationScope = WdfSynchronizationScopeNone;
    attributes.EvtCleanupCallback = ControlEvtDeviceCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;

    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    context = ControlGetContext(device);
    ControlSessionInitialize(context);
    context->TestObserverEnabled = TRUE;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &context->OpenLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &context->FriendlyNameLock);
    if (NT_SUCCESS(status)) {
        ControlFriendlyNameInitialize(context);
        (void)ControlFriendlyNameRegister(context, WdfDriverWdmGetDriverObject(Driver));
    } else {
        context->FriendlyNameLock = NULL;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = ControlEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return WdfDeviceCreateDeviceInterface(device, (LPGUID)&GUID_YUMEDISK_CONTROL, NULL);
}

