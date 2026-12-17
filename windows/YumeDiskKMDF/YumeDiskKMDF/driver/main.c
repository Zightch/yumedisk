/*++
    driver/main.c - KMDF entry and the bus device start/stop callbacks.
--*/

#include "../bus/bus.h"
#include "../device/device.h"

static
NTSTATUS
ControlEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    return ControlBusRegisterDiskNotifications(ControlGetDeviceContext(Device));
}

static NTSTATUS
ControlEvtD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    ControlDeviceSetPower(ControlGetDeviceContext(Device), ControlPowerOnline);
    return STATUS_SUCCESS;
}

static NTSTATUS
ControlEvtD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);
    BOOLEAN sleeping = Target != WdfPowerDeviceD3Final &&
        (action == PowerActionSleep || action == PowerActionHibernate);
    ControlDeviceSetPower(ControlGetDeviceContext(Device),
                          sleeping ? ControlPowerSleep : ControlPowerOffline);
    return STATUS_SUCCESS;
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

    ControlDeviceSetPower(context, ControlPowerOffline);
    ControlBusRemoveAllChildren(context);
    ControlBusUnregisterDiskNotifications(context);

    return STATUS_SUCCESS;
}

static
NTSTATUS
ControlEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
    pnpCallbacks.EvtDeviceD0Entry = ControlEvtD0Entry;
    pnpCallbacks.EvtDeviceD0Exit = ControlEvtD0Exit;
    pnpCallbacks.EvtDevicePrepareHardware = ControlEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = ControlEvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    return ControlDeviceCreate(DeviceInit);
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
