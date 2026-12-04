#pragma once

#include "defs.h"

BOOLEAN
DiskIsUsableTargetId(
    _In_ ULONG TargetId
);

BOOLEAN
DiskIsTargetVisible(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UCHAR TargetId
);

VOID
DiskInitMessageStatus(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG Command,
    _In_ NTSTATUS Status,
    _In_ ULONG PayloadLength
);

VOID
DiskCompleteIoctlSrb(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ PSRB_IO_CONTROL SrbIoControl,
    _In_ NTSTATUS Status,
    _In_ ULONG ResponseLength
);

VOID
DiskCompleteScsiSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status,
    _In_ ULONG DataTransferLength
);

NTSTATUS
DiskClaimSessionLocked(
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ const YUMEDISK_HEADER* Header
);

/* 拆视图：只清 MediaBase/MediaSize 并返回旧基址，任何 IRQL 安全。旧视图由
   DiskQueueDetachedStorage 挂链，交给每盘的 PASSIVE work item 释放。 */
PVOID
DiskDetachDiskStorage(
    _Inout_ PYUME_DISK Disk
);

/* 把 DiskDetachDiskStorage 摘下的基址挂进待释放链；同一盘只排一个 work
   item，其余 detach 由它顺序排空。可在 DISPATCH 调用。 */
VOID
DiskQueueDetachedStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk,
    _In_opt_ PVOID MediaBase
);

/* 初始化每盘的待释放链、work item 和卸载握手事件。adapter 初始化时调用。 */
VOID
DiskInitializeStorageRelease(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk
);

/* adapter 卸载：置 Shutdown、等工作 item 收尾，再在 PASSIVE 同步摘掉仍挂着
   的视图并排空待释放链。调用后该盘不会再有任何迟到的释放 work item。 */
VOID
DiskShutdownTargetStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk
);

BOOLEAN
DiskDeactivateTarget(
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId
);

/* 生命周期栅栏：CreateDisk 与宿主的 RemoveDisk/系统移除互斥。返回 FALSE
   表示旧的移除还在进行，调用者不要改动 target 状态。 */
BOOLEAN
DiskTryAcquireTargetLifecycle(
    _Inout_ PYUME_DISK Disk
);

VOID
DiskReleaseTargetLifecycle(
    _Inout_ PYUME_DISK Disk
);

/* 清扫专用：一次取全部可用 target 的生命周期栅栏，all-or-nothing。返回
   FALSE 表示没有取到，已经取得的栅栏已全部释放，调用方按 BUSY 重试。 */
BOOLEAN
DiskTryAcquireAllTargetLifecycles(
    _Inout_ PDEVICE_CONTEXT Extension
);

VOID
DiskReleaseAllTargetLifecycles(
    _Inout_ PDEVICE_CONTEXT Extension
);

BOOLEAN
DiskTryMarkPendingDataChangedUa(
    _Inout_ PYUME_DISK Disk
);

BOOLEAN
DiskTryConsumePendingDataChangedUa(
    _Inout_ PYUME_DISK Disk
);

ULONG
DiskRegisterTargetAsyncNotifications(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);

ULONG
DiskNotifyTargetMediaStatus(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
);
