#pragma once

#include "../core/defs.h"

/*
 * Friendly name plumbing. The name is registered before CreateDisk is
 * forwarded and revoked when the create fails or the disk is removed; the
 * PnP disk-interface arrival notification writes it onto the disk PDO.
 */
NTSTATUS
ControlFriendlyNameRegister(
    _In_ PCTRL_DEVICE Device);

VOID
ControlFriendlyNameUnregister(
    _In_ PCTRL_DEVICE Device);

VOID
ControlFriendlyNamePrepare(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId,
    _In_ const WCHAR *Name);

VOID
ControlFriendlyNameCancel(
    _In_ PCTRL_DEVICE Device,
    _In_ ULONG TargetId);

VOID
ControlFriendlyNameCancelAll(
    _In_ PCTRL_DEVICE Device);
