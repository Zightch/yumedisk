#pragma once

#include "device.h"

VOID
ControlFriendlyNameInitialize(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
);

NTSTATUS
ControlFriendlyNameRegister(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ PDRIVER_OBJECT DriverObject
);

VOID
ControlFriendlyNameUnregister(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
);

VOID
ControlFriendlyNamePrepare(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ const YUMEDISK_CREATE_DISK* Request
);

VOID
ControlFriendlyNameCancelTarget(
    _Inout_ PCTRL_DEVICE_CONTEXT Context,
    _In_ UINT32 TargetId
);

VOID
ControlFriendlyNameCancelAll(
    _Inout_ PCTRL_DEVICE_CONTEXT Context
);
