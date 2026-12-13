/*++
    driver/main.c - KMDF entry and the bus device start/stop callbacks.

    Child reporting happens only after EvtDevicePrepareHardware enqueued the
    start work item; the CreateDisk transaction waits for that item before it
    adds a child description. On release every child description is marked
    missing so PnP removes the child devices with the bus.
--*/

#include "../bus/bus.h"
#include "../core/defs.h"
#include "../device/device.h"

static
NTSTATUS
ControlEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PCONTROL_DEVICE context;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context = ControlGetDeviceContext(Device);

    /* Reporting is only valid once the device is started; the actual child
       descriptions are added by CreateDisk after this item has run. */
    ControlBusStartWorkItem(context);

    /*
     * Register the disk interface observer here, not in EvtDeviceAdd: the
     * cleanup path unregisters it, and a device that never reached
     * PrepareHardware never registers at all.
     */
    return ControlBusRegisterDiskNotifications(context);
}

static
NTSTATUS
ControlEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    PCONTROL_DEVICE context;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context = ControlGetDeviceContext(Device);

    /* Children go away with the bus; no timeout and no retry. */
    ControlBusRemoveAllChildren(context);

    /* PASSIVE-only drain of the start observer; EvtDeviceCleanup runs too
       late (and possibly at DISPATCH) for WdfWorkItemFlush. */
    ControlBusTeardown(context);

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDevicePrepareHardware = ControlEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = ControlEvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    status = ControlDeviceCreate(DeviceInit, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ControlEvtDeviceAdd);

    return WdfDriverCreate(DriverObject,
                           RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES,
                           &config,
                           WDF_NO_HANDLE);
}
