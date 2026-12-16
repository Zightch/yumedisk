#pragma once

#include "../core/defs.h"

NTSTATUS
ControlBusInitialize(
    _In_ PCONTROL_DEVICE Device);

/* Child start report from the SCSI miniport (IOCTL_YUMEDISK_ADAPTER_STATE). */
VOID
ControlBusHandleAdapterState(
    _In_ PCONTROL_DEVICE Device,
    _In_ WDFREQUEST Request);

/* SCSI PrepareReady handshake (IOCTL_YUMEDISK_PREPARE_READY). */
VOID
ControlBusHandlePrepareReady(
    _In_ PCONTROL_DEVICE Device,
    _In_ WDFREQUEST Request);

/* 磁盘接口到达通知：把 CreateDisk.FriendlyName 写到磁盘 PDO 上。 */
NTSTATUS
ControlBusRegisterDiskNotifications(
    _In_ PCONTROL_DEVICE Device);

VOID
ControlBusUnregisterDiskNotifications(
    _In_ PCONTROL_DEVICE Device);

NTSTATUS
ControlBusReportChild(
    _In_ PCONTROL_DEVICE Device,
    _In_ PCONTROL_DISK Disk);

VOID
ControlBusRemoveChild(
    _In_ PCONTROL_DISK Disk,
    _In_ ULONG64 Generation);

VOID
ControlBusRemoveAllChildren(
    _In_ PCONTROL_DEVICE Device);
