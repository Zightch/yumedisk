#include "media.h"

#include "..\core\protocol.h"

/* The media view is mapped from the app's section, and its pages are locked
   when the disk is created. That is what lets this copy run inside HwStartIo:
   a pageable view would fault at raised IRQL, a locked one cannot. */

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
    PMDL mediaMdl;
    UINT64 mediaSize;
    UINT64 offset;
    UINT64 sectorSize;
    KIRQL oldIrql;
    YUME_MEDIA_RESULT result;

    result = YumeMediaNotMapped;

    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = (PUCHAR)Disk->MediaBase;
    mediaMdl = Disk->MediaMdl;
    mediaSize = Disk->MediaSize;
    sectorSize = Disk->SectorSize;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    if (mediaBase != NULL && mediaMdl != NULL) {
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

    result = DiskMediaTransferLocked(disk, Lba, DataLength, (PUCHAR)Srb->DataBuffer, Write);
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
