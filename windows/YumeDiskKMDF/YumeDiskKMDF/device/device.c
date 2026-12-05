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

    WdfDeviceInitSetExclusive(DeviceInit, TRUE);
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

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfSpinLockCreate(&attributes, &context->FriendlyNameLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ControlFriendlyNameInitialize(context);
    /* friendly-name 映射是控制设备承诺的能力：CreateDisk 带名字，PnP 通知
       到达后把它写到对应磁盘上。注册失败意味着这个名字永远不会生效，所以
       让 AddDevice 失败，而不是启动一个静默失去该能力的设备。 */
    status = ControlFriendlyNameRegister(context, WdfDriverWdmGetDriverObject(Driver));
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = ControlEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return WdfDeviceCreateDeviceInterface(device, (LPGUID)&GUID_YUMEDISK_CONTROL, NULL);
}

