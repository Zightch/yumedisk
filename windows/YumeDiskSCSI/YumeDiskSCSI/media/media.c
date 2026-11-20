#include "media.h"

#include "..\core\memory.h"
#include "..\core\protocol.h"

/* The media view is mapped from the app's section, and its pages are locked
   when the disk is created. That is what lets this copy run inside HwStartIo:
   a pageable view would fault at raised IRQL, a locked one cannot. */

NTSTATUS
DiskMediaLockView(
    _In_ PVOID Base,
    _In_ UINT64 Length,
    _Outptr_result_maybenull_ PMDL** MediaMdls,
    _Out_ ULONG* MediaMdlCount
)
{
    PMDL* mdls;
    UINT64 chunkCount64;
    ULONG chunkCount;
    ULONG lockedCount;
    ULONG index;

    *MediaMdls = NULL;
    *MediaMdlCount = 0;
    if (Length == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Count in 64 bits before narrowing: casting first would wrap a huge
       length to a small count and lock only part of the view. */
    chunkCount64 = Length / YUMEDISK_MEDIA_MDL_CHUNK_BYTES;
    if ((Length % YUMEDISK_MEDIA_MDL_CHUNK_BYTES) != 0) {
        chunkCount64++;
    }
    if (Length > (UINT64)(SIZE_T)-1 ||
        chunkCount64 == 0 ||
        chunkCount64 > (UINT64)(MAXULONG / (ULONG)sizeof(PMDL))) {
        return STATUS_INVALID_PARAMETER;
    }
    chunkCount = (ULONG)chunkCount64;

    mdls = (PMDL*)DiskAlloc((SIZE_T)chunkCount * sizeof(PMDL));
    if (mdls == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    lockedCount = 0;
    for (index = 0; index < chunkCount; ++index) {
        UINT64 offset;
        UINT64 remaining;
        ULONG chunkBytes;
        PMDL mdl;

        offset = (UINT64)index * YUMEDISK_MEDIA_MDL_CHUNK_BYTES;
        remaining = Length - offset;
        chunkBytes = (ULONG)(remaining < YUMEDISK_MEDIA_MDL_CHUNK_BYTES
                                 ? remaining
                                 : YUMEDISK_MEDIA_MDL_CHUNK_BYTES);

        mdl = IoAllocateMdl(
            (PUCHAR)Base + (SIZE_T)offset,
            chunkBytes,
            FALSE,
            FALSE,
            NULL);
        if (mdl != NULL) {
            __try {
                MmProbeAndLockPages(mdl, KernelMode, IoModifyAccess);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                IoFreeMdl(mdl);
                mdl = NULL;
            }
        }
        if (mdl == NULL) {
            DiskMediaReleaseView(mdls, lockedCount);
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        mdls[lockedCount] = mdl;
        lockedCount++;
    }

    *MediaMdls = mdls;
    *MediaMdlCount = lockedCount;
    return STATUS_SUCCESS;
}

VOID
DiskMediaReleaseView(
    _In_opt_ PMDL* MediaMdls,
    _In_ ULONG MediaMdlCount
)
{
    ULONG index;

    if (MediaMdls == NULL) {
        return;
    }

    for (index = 0; index < MediaMdlCount; ++index) {
        if (MediaMdls[index] != NULL) {
            MmUnlockPages(MediaMdls[index]);
            IoFreeMdl(MediaMdls[index]);
        }
    }

    DiskFree(MediaMdls);
}

/* Copy between an SRB buffer and the mapped view. The caller already holds the
   disk rundown, so the view cannot be unmapped while this runs. */
static
YUME_MEDIA_RESULT
DiskMediaTransferLocked(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _Inout_updates_bytes_(DataLength) PUCHAR DataBuffer,
    _In_ BOOLEAN Write
)
{
    PUCHAR mediaBase;
    ULONG mediaMdlCount;
    UINT64 mediaSize;
    UINT64 offset;
    UINT64 sectorSize;
    KIRQL oldIrql;
    YUME_MEDIA_RESULT result;

    result = YumeMediaNotMapped;

    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = (PUCHAR)Disk->MediaBase;
    mediaMdlCount = Disk->MediaMdlCount;
    mediaSize = Disk->MediaSize;
    sectorSize = Disk->SectorSize;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    if (mediaBase != NULL && mediaMdlCount != 0) {
        if (DataLength == 0u) {
            return YumeMediaServed;
        }

        result = YumeMediaOutOfRange;
        if (sectorSize != 0u && Lba <= (MAXULONGLONG / sectorSize)) {
            offset = Lba * sectorSize;
            if (offset <= mediaSize &&
                (UINT64)DataLength <= (mediaSize - offset)) {
                if (Write) {
                    RtlCopyMemory(
                        mediaBase + offset,
                        DataBuffer,
                        (SIZE_T)DataLength);
                } else {
                    RtlCopyMemory(
                        DataBuffer,
                        mediaBase + offset,
                        (SIZE_T)DataLength);
                }
                result = YumeMediaServed;
            }
        }
    }

    return result;
}

BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
)
{
    PDEVICE_CONTEXT extension;
    PYUME_DISK disk;
    YUME_MEDIA_RESULT result;
    NTSTATUS status;
    ULONG completed;
    BOOLEAN counted;
    KIRQL oldIrql;

    extension = (PDEVICE_CONTEXT)DeviceExtension;
    if (TargetId >= extension->MaxTargets ||
        DataLength > YUMEDISK_MEDIA_DIRECT_MAX_BYTES) {
        return FALSE;
    }

    disk = &extension->Disk[TargetId];
    /* Take the rundown before touching the view: a reset clears MediaBase and
       then waits for every transfer that already took it, so the mapping stays
       valid until this copy is done. */
    if (!ExAcquireRundownProtection(&disk->MediaRundown)) {
        return FALSE;
    }

    counted = FALSE;
    if (Write) {
        /* 直写不进 PendingWrites，用 per-target 计数让 STOP 的水位排空也能
           等它。置 EjectPending 和这里取计数在同一把写队列锁下：要么这次
           直写先计数、排空会等待，要么这里看到 EjectPending 后拒绝，交给
           批量写入口返回 ABORTED COMMAND。复制结束后在同一把锁下减计数。 */
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        if (DiskIsEjectPending(disk) ||
            disk->Removing ||
            !disk->Present ||
            !disk->Configured) {
            KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
            ExReleaseRundownProtection(&disk->MediaRundown);
            return FALSE;
        }
        disk->Queue.DirectWriteInFlight++;
        counted = TRUE;
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }

    result = DiskMediaTransferLocked(disk, Lba, DataLength, (PUCHAR)Srb->DataBuffer, Write);

    if (counted) {
        /* 复制结束后在同一把写队列锁下复查并减计数：若这段期间 EjectPending
           已经置位，本次写在置位前就被接受、数据已复制，排空等的正是这个
           计数；减到 0 后 worker 才会继续交付 StopPending。 */
        KeAcquireSpinLock(&disk->Queue.WriteQueueLock, &oldIrql);
        (VOID)DiskIsEjectPending(disk);
        disk->Queue.DirectWriteInFlight--;
        KeReleaseSpinLock(&disk->Queue.WriteQueueLock, oldIrql);
    }
    ExReleaseRundownProtection(&disk->MediaRundown);

    switch (result) {
    case YumeMediaServed:
        status = STATUS_SUCCESS;
        completed = DataLength;
        break;
    case YumeMediaOutOfRange:
        status = STATUS_INVALID_PARAMETER;
        completed = 0;
        break;
    default:
        /* No view: let the caller queue the SRB on the batch path. */
        return FALSE;
    }

    DiskCompleteScsiSrb(extension, Srb, status, completed);
    return TRUE;
}
