#include "protocol.h"

#include <ntddscsi.h>

#include "../media/media.h"
#include "memory.h"

/* 一个已从 target 摘下、等待 PASSIVE work item 释放的系统视图。
   LIST_ENTRY 由 Disk->PendingMediaLock 保护，MediaBase 在挂链后不再变化。 */
typedef struct _YUME_PENDING_MEDIA_VIEW {
    LIST_ENTRY Link;
    PVOID MediaBase;
} YUME_PENDING_MEDIA_VIEW, *PYUME_PENDING_MEDIA_VIEW;

static
PSRBEX_DATA_SCSI_CDB16
DiskGetScsiCdbExData(
    _In_ PSTORAGE_REQUEST_BLOCK Srb
)
{
    PUCHAR base;
    ULONG offset;
    PSRBEX_DATA exData;

    if (Srb == NULL ||
        Srb->NumSrbExData != 1 ||
        Srb->SrbExDataOffset == NULL) {
        return NULL;
    }

    offset = Srb->SrbExDataOffset[0];
    if (offset == 0 || offset >= Srb->SrbLength) {
        return NULL;
    }

    base = (PUCHAR)Srb;
    exData = (PSRBEX_DATA)(base + offset);
    if (exData->Type != SrbExDataTypeScsiCdb16) {
        return NULL;
    }

    return (PSRBEX_DATA_SCSI_CDB16)exData;
}

static
UCHAR
DiskMapNtStatusToSrbStatus(
    _In_ NTSTATUS Status
)
{
    if (NT_SUCCESS(Status)) {
        return SRB_STATUS_SUCCESS;
    }

    switch (Status) {
    case STATUS_CANCELLED:
        return SRB_STATUS_ABORTED;
    case STATUS_MEDIA_WRITE_PROTECTED:
        return SRB_STATUS_ERROR;
    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_NOT_FOUND:
        return SRB_STATUS_NO_DEVICE;
    case STATUS_BUFFER_TOO_SMALL:
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_DEVICE_REQUEST:
        return SRB_STATUS_INVALID_REQUEST;
    default:
        return SRB_STATUS_ERROR;
    }
}

static
VOID
DiskFillSenseBuffer(
    _Inout_ PSRBEX_DATA_SCSI_CDB16 Cdb16,
    _In_ NTSTATUS Status
)
{
    PUCHAR senseBuffer;
    UCHAR senseLength;
    UCHAR senseKey;

    if (Cdb16 == NULL || Cdb16->SenseInfoBuffer == NULL || Cdb16->SenseInfoBufferLength == 0) {
        return;
    }

    senseBuffer = (PUCHAR)Cdb16->SenseInfoBuffer;
    senseLength = min(Cdb16->SenseInfoBufferLength, 18u);
    RtlZeroMemory(senseBuffer, senseLength);

    if (Status == STATUS_MEDIA_WRITE_PROTECTED) {
        senseKey = SCSI_SENSE_DATA_PROTECT;
    } else if (Status == STATUS_DEVICE_DOES_NOT_EXIST ||
        Status == STATUS_DEVICE_NOT_CONNECTED ||
        Status == STATUS_NO_SUCH_DEVICE) {
        senseKey = SCSI_SENSE_NOT_READY;
    } else if (Status == STATUS_INVALID_PARAMETER ||
        Status == STATUS_INVALID_DEVICE_REQUEST ||
        Status == STATUS_BUFFER_TOO_SMALL) {
        senseKey = SCSI_SENSE_ILLEGAL_REQUEST;
    } else {
        senseKey = SCSI_SENSE_HARDWARE_ERROR;
    }

    senseBuffer[0] = 0x70;
    if (senseLength > 2) {
        senseBuffer[2] = senseKey;
    }
    if (senseLength > 7) {
        senseBuffer[7] = (UCHAR)(senseLength - 8);
    }
    if (Status == STATUS_MEDIA_WRITE_PROTECTED) {
        if (senseLength > 12) {
            senseBuffer[12] = 0x27;
        }
        if (senseLength > 13) {
            senseBuffer[13] = 0x00;
        }
    }
    Cdb16->SenseInfoBufferLength = senseLength;
}

BOOLEAN
DiskIsUsableTargetId(
    _In_ ULONG TargetId
)
{
    return TargetId <= YUMEDISK_MAX_USABLE_TARGET_ID;
}

BOOLEAN
DiskIsTargetVisible(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ UCHAR TargetId
)
{
    if (TargetId >= Extension->MaxTargets || !DiskIsUsableTargetId(TargetId)) {
        return FALSE;
    }

    return Extension->Disk[TargetId].Configured && Extension->Disk[TargetId].Present;
}

VOID
DiskInitMessageStatus(
    _Inout_ PYUMEDISK_MESSAGE Message,
    _In_ ULONG Command,
    _In_ NTSTATUS Status,
    _In_ ULONG PayloadLength
)
{
    Message->Header.Command = Command;
    Message->Header.Status = Status;
    Message->Header.Reserved0 = 0u;
    Message->Header.PayloadLength = PayloadLength;
    Message->Header.Size = YUMEDISK_MESSAGE_BASE_SIZE + PayloadLength;
    Message->Header.Reserved1 = 0u;
}

VOID
DiskCompleteIoctlSrb(
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ PSRB_IO_CONTROL SrbIoControl,
    _In_ NTSTATUS Status,
    _In_ ULONG ResponseLength
)
{
    SrbIoControl->ReturnCode = (ULONG)Status;
    SrbIoControl->Length = ResponseLength;
    Srb->DataTransferLength = sizeof(SRB_IO_CONTROL) + ResponseLength;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
}

VOID
DiskCompleteScsiSrb(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ NTSTATUS Status,
    _In_ ULONG DataTransferLength
)
{
    PSRBEX_DATA_SCSI_CDB16 cdb16;

    cdb16 = DiskGetScsiCdbExData(Srb);
    if (NT_SUCCESS(Status)) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->DataTransferLength = DataTransferLength;
        if (cdb16 != NULL) {
            cdb16->ScsiStatus = SCSISTAT_GOOD;
            cdb16->SenseInfoBufferLength = 0;
        }
    } else {
        Srb->SrbStatus = DiskMapNtStatusToSrbStatus(Status);
        Srb->DataTransferLength = 0;
        if (cdb16 != NULL) {
            cdb16->ScsiStatus = SCSISTAT_CHECK_CONDITION;
            DiskFillSenseBuffer(cdb16, Status);
        }
    }

    StorPortNotification(RequestComplete, DeviceExtension, Srb);
}

PVOID
DiskDetachDiskStorage(
    _Inout_ PYUME_DISK Disk
)
{
    KIRQL oldIrql;
    PVOID mediaBase;

    /* IRQL-safe: clear the view before waiting. A direct I/O that has not taken
       the rundown yet then sees no media and falls back to the queue. The wait
       and the unmap happen later, on PASSIVE. */
    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = Disk->MediaBase;
    Disk->MediaBase = NULL;
    Disk->MediaSize = 0;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    return mediaBase;
}

static
VOID
DiskReleaseDetachedStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk,
    _In_opt_ PVOID MediaBase
)
{
    UNREFERENCED_PARAMETER(Extension);

    if (MediaBase == NULL) {
        return;
    }

    /* PASSIVE only. The wait covers every direct I/O that already took the
       rundown for this view; while the rundown is being released and until
       ExReInitializeRundownProtection, new acquisitions fail and fall back to
       the batch path. That fallback is expected, not an error: it is the
       price of never blocking HwStartIo. */
    ExWaitForRundownProtectionRelease(&Disk->MediaRundown);
    MmUnmapViewInSystemSpace(MediaBase);
    ExReInitializeRundownProtection(&Disk->MediaRundown);
}

static
VOID
DiskDrainDetachedStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk
)
{
    for (;;) {
        KIRQL oldIrql;
        PLIST_ENTRY entry;
        PYUME_PENDING_MEDIA_VIEW view;

        KeAcquireSpinLock(&Disk->PendingMediaLock, &oldIrql);
        if (IsListEmpty(&Disk->PendingMediaViews)) {
            KeReleaseSpinLock(&Disk->PendingMediaLock, oldIrql);
            break;
        }
        entry = RemoveHeadList(&Disk->PendingMediaViews);
        KeReleaseSpinLock(&Disk->PendingMediaLock, oldIrql);

        view = CONTAINING_RECORD(entry, YUME_PENDING_MEDIA_VIEW, Link);
        DiskReleaseDetachedStorage(Extension, Disk, view->MediaBase);
        DiskFree(view);
    }
}

static
VOID
DiskStorageReleaseWorkRoutine(
    _In_ PVOID Context
)
{
    PYUME_DISK disk;
    PDEVICE_CONTEXT extension;
    KIRQL oldIrql;

    disk = CONTAINING_RECORD(Context, YUME_DISK, StorageReleaseWork);
    extension = (PDEVICE_CONTEXT)disk->DeviceExtension;

    DiskDrainDetachedStorage(extension, disk);

    KeAcquireSpinLock(&disk->PendingMediaLock, &oldIrql);
    /* 清零和 signal 在同一把锁内完成：DiskShutdownTargetStorage 也在锁内
       读 Queued，看到 0 时 work item 已经不会再访问这块盘（锁外只剩释放
       自旋锁和返回），extension 可以安全释放。 */
    InterlockedExchange(&disk->StorageReleaseQueued, 0);
    KeSetEvent(&disk->StorageReleaseEvent, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&disk->PendingMediaLock, oldIrql);
}

VOID
DiskQueueDetachedStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk,
    _In_opt_ PVOID MediaBase
)
{
    PYUME_PENDING_MEDIA_VIEW view;
    KIRQL oldIrql;
    BOOLEAN queue;

    UNREFERENCED_PARAMETER(Extension);

    if (MediaBase == NULL) {
        return;
    }

    /* 非分页池分配在 DISPATCH 也合法。分配失败时既不能在这里等 rundown，
       也不能 unmap：旧视图的地址只能有意泄漏（MediaBase 已清空，之后不会
       再被访问），保证拆除路径不会因为缺少簿记而阻塞或访问已失效的视图。 */
    view = (PYUME_PENDING_MEDIA_VIEW)DiskAlloc(sizeof(*view));
    if (view == NULL) {
        return;
    }

    view->MediaBase = MediaBase;

    KeAcquireSpinLock(&Disk->PendingMediaLock, &oldIrql);
    InsertTailList(&Disk->PendingMediaViews, &view->Link);
    if (Disk->StorageReleaseShutdown != 0) {
        /* adapter 卸载中：不再排 work item，残留节点由
           DiskShutdownTargetStorage 在 PASSIVE 同步排空。 */
        queue = FALSE;
    } else {
        queue = (InterlockedCompareExchange(
            &Disk->StorageReleaseQueued,
            1,
            0) == 0);
    }
    KeReleaseSpinLock(&Disk->PendingMediaLock, oldIrql);

    if (queue) {
        ExQueueWorkItem(&Disk->StorageReleaseWork, CriticalWorkQueue);
    }
}

VOID
DiskInitializeStorageRelease(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk
)
{
    Disk->DeviceExtension = Extension;
    KeInitializeSpinLock(&Disk->PendingMediaLock);
    InitializeListHead(&Disk->PendingMediaViews);
    KeInitializeEvent(&Disk->StorageReleaseEvent, NotificationEvent, FALSE);
    InterlockedExchange(&Disk->StorageReleaseQueued, 0);
    InterlockedExchange(&Disk->StorageReleaseShutdown, 0);
    ExInitializeWorkItem(
        &Disk->StorageReleaseWork,
        DiskStorageReleaseWorkRoutine,
        &Disk->StorageReleaseWork);
}

VOID
DiskShutdownTargetStorage(
    _In_ PDEVICE_CONTEXT Extension,
    _Inout_ PYUME_DISK Disk
)
{
    KIRQL oldIrql;
    PVOID mediaBase;

    /* PASSIVE（HwFreeAdapterResources）。先从入口挡住新的 work item，再把
       可能还在运行的最后一个等完。signal 在 PendingMediaLock 内发出、
       clear 也在这把锁内做，因此不会丢掉“Queued 刚归零”的唤醒。 */
    KeAcquireSpinLock(&Disk->PendingMediaLock, &oldIrql);
    InterlockedExchange(&Disk->StorageReleaseShutdown, 1);
    KeReleaseSpinLock(&Disk->PendingMediaLock, oldIrql);

    for (;;) {
        LONG queued;

        KeAcquireSpinLock(&Disk->PendingMediaLock, &oldIrql);
        queued = InterlockedCompareExchange(
            &Disk->StorageReleaseQueued,
            0,
            0);
        if (queued != 0) {
            KeClearEvent(&Disk->StorageReleaseEvent);
        }
        KeReleaseSpinLock(&Disk->PendingMediaLock, oldIrql);

        if (queued == 0) {
            break;
        }

        KeWaitForSingleObject(
            &Disk->StorageReleaseEvent,
            Executive,
            KernelMode,
            FALSE,
            NULL);
    }

    /* target 在卸载前没被 deactivate 过时视图还挂着：同步摘掉，再排空卸载
       开始时已经挂上链（Shutdown 之后只挂链、不排队）的节点。 */
    mediaBase = DiskDetachDiskStorage(Disk);
    DiskReleaseDetachedStorage(Extension, Disk, mediaBase);
    DiskDrainDetachedStorage(Extension, Disk);
}

BOOLEAN
DiskDeactivateTarget(
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId
)
{
    PYUME_DISK disk;
    KIRQL oldIrql;

    if (Extension == NULL ||
        TargetId >= Extension->MaxTargets ||
        !DiskIsUsableTargetId(TargetId)) {
        return FALSE;
    }

    disk = &Extension->Disk[TargetId];

    /* 状态切换和实例号递增互斥：CreateDisk 在 InstanceLock 内递增实例号
       并重置队列，这里在同一个锁内把 target 从可见状态摘掉，读写在
       Present 清掉之前到达也会被 Removing 挡住。 */
    KeAcquireSpinLock(&disk->InstanceLock, &oldIrql);
    if (!disk->Present) {
        KeReleaseSpinLock(&disk->InstanceLock, oldIrql);
        return FALSE;
    }

    InterlockedExchange(&disk->Removing, TRUE);
    disk->Configured = FALSE;
    disk->Present = FALSE;
    disk->ReadOnly = FALSE;
    disk->PendingDataChangedUa = FALSE;
    /* 弹出等待属于被移除的这个实例；新实例重新从 0 开始。成功弹出后
       EjectPending 会保留到这次移除，失败重试则在此之前已经清过。 */
    InterlockedExchange(&disk->EjectPending, 0);
    KeReleaseSpinLock(&disk->InstanceLock, oldIrql);

    /* HwStartIo 可能在 DISPATCH：这里只摘视图，等待与 unmap 交给 PASSIVE
       work item。 */
    DiskQueueDetachedStorage(
        Extension,
        disk,
        DiskDetachDiskStorage(disk));
    return TRUE;
}

BOOLEAN
DiskTryAcquireTargetLifecycle(
    _Inout_ PYUME_DISK Disk
)
{
    if (Disk == NULL) {
        return FALSE;
    }

    return InterlockedCompareExchange(&Disk->LifecycleBusy, 1, 0) == 0;
}

VOID
DiskReleaseTargetLifecycle(
    _Inout_ PYUME_DISK Disk
)
{
    if (Disk != NULL) {
        InterlockedExchange(&Disk->LifecycleBusy, 0);
    }
}

BOOLEAN
DiskTryAcquireAllTargetLifecycles(
    _Inout_ PDEVICE_CONTEXT Extension
)
{
    ULONG index;

    if (Extension == NULL) {
        return FALSE;
    }

    /* 清扫要与建盘、单盘移除、系统移除互斥，必须一次拿住全部可用 target。
       任一个失败就反向释放已经拿到的，调用方按 BUSY 重试；部分持有会让
       清扫和另一个入口同时改同一批 target。 */
    for (index = YUMEDISK_MIN_TARGET_ID;
         index <= YUMEDISK_MAX_USABLE_TARGET_ID;
         ++index) {
        if (!DiskTryAcquireTargetLifecycle(&Extension->Disk[index])) {
            while (index > YUMEDISK_MIN_TARGET_ID) {
                --index;
                DiskReleaseTargetLifecycle(&Extension->Disk[index]);
            }
            return FALSE;
        }
    }

    return TRUE;
}

VOID
DiskReleaseAllTargetLifecycles(
    _Inout_ PDEVICE_CONTEXT Extension
)
{
    ULONG index;

    if (Extension == NULL) {
        return;
    }

    /* 只在整个清扫持有全部栅栏时调用；此时全部可用 target 都归清扫所有，
       逐个释放不会碰到其他入口的栅栏。 */
    for (index = YUMEDISK_MIN_TARGET_ID;
         index <= YUMEDISK_MAX_USABLE_TARGET_ID;
         ++index) {
        DiskReleaseTargetLifecycle(&Extension->Disk[index]);
    }
}

BOOLEAN
DiskTryMarkPendingDataChangedUa(
    _Inout_ PYUME_DISK Disk
)
{
    KIRQL oldIrql;
    BOOLEAN marked;

    marked = FALSE;
    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    if (!Disk->PendingDataChangedUa) {
        Disk->PendingDataChangedUa = TRUE;
        marked = TRUE;
    }
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);
    return marked;
}

BOOLEAN
DiskTryConsumePendingDataChangedUa(
    _Inout_ PYUME_DISK Disk
)
{
    KIRQL oldIrql;
    BOOLEAN consumed;

    consumed = FALSE;
    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    if (Disk->PendingDataChangedUa) {
        Disk->PendingDataChangedUa = FALSE;
        consumed = TRUE;
    }
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);
    return consumed;
}

static
VOID
DiskBuildTargetAddress(
    _In_ UCHAR TargetId,
    _Out_ PSTOR_ADDR_BTL8 Address
)
{
    RtlZeroMemory(Address, sizeof(*Address));
    Address->Type = STOR_ADDRESS_TYPE_BTL8;
    Address->AddressLength = STOR_ADDR_BTL8_ADDRESS_LENGTH;
    Address->Path = 0;
    Address->Target = TargetId;
    Address->Lun = 0;
}

ULONG
DiskRegisterTargetAsyncNotifications(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    STOR_ADDR_BTL8 address;
    STOR_UNIT_ATTRIBUTES attributes;

    DiskBuildTargetAddress(TargetId, &address);
    RtlZeroMemory(&attributes, sizeof(attributes));
    attributes.DeviceAttentionSupported = 1;
    attributes.AsyncNotificationSupported = 1;

    return StorPortSetUnitAttributes(DeviceExtension, (PSTOR_ADDRESS)&address, attributes);
}

ULONG
DiskNotifyTargetMediaStatus(
    _In_ PVOID DeviceExtension,
    _In_ UCHAR TargetId
)
{
    STOR_ADDR_BTL8 address;

    DiskBuildTargetAddress(TargetId, &address);
    return StorPortAsyncNotificationDetected(
        DeviceExtension,
        (PSTOR_ADDRESS)&address,
        RAID_ASYNC_NOTIFY_FLAG_MEDIA_STATUS);
}

NTSTATUS
DiskClaimSessionLocked(
    _Inout_ PDEVICE_CONTEXT Extension,
    _In_ const YUMEDISK_HEADER* Header
)
{
    /* These carry the endpoint lifecycle, not slot traffic, and they must not
       adopt a session. A close flag clears CurrentSessionId, and the detach
       that follows still names the closed session: letting it claim an empty
       slot puts that id straight back and locks the miniport until the adapter
       is restarted. The attach adopts the session explicitly instead, so an
       idle endpoint always accepts the next session. */
    if (Header->Command == YumeDiskCommandQueryScsiInfo ||
        Header->Command == YumeDiskCommandAttachControl ||
        Header->Command == YumeDiskCommandDetachControl) {
        return STATUS_SUCCESS;
    }

    if (Header->SessionId == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Extension->CurrentSessionId == 0) {
        /* 关闭会话会清空会话号，之后只有 AttachControl 可以重新建立会话；
           它走上面的生命周期分支，在处理函数里显式认领。迟到的 CreateDisk
           和数据命令不能把已关闭的会话号装回来。 */
        return STATUS_DEVICE_NOT_READY;
    }

    if (Extension->CurrentSessionId != Header->SessionId) {
        return STATUS_SHARING_VIOLATION;
    }

    return STATUS_SUCCESS;
}
