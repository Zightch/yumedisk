#include "media.h"

#include "..\core\memory.h"
#include "..\core\protocol.h"

/* The media view is pageable for every section, file or memory. All direct
   SRBs are copied by the per-disk PASSIVE_LEVEL media worker; MediaBase is the
   only common precondition. */

/* Copy between an SRB buffer and the mapped view. The caller already holds the
   disk rundown, so the view cannot be unmapped while this runs.

   The view range is locked for the duration of the copy. A page-in failure
   (media gone, file system error, section revoked) then shows up as a failed
   lock instead of a kernel exception escaping the worker thread, and it fails
   only this SRB. A write never leaves a half-copied range behind, because the
   pages are resident before the first byte is copied. */
YUME_MEDIA_RESULT
DiskMediaTransfer(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _Inout_updates_bytes_(DataLength) PUCHAR DataBuffer,
    _In_ BOOLEAN Write
)
{
    PUCHAR mediaBase;
    UINT64 mediaSize;
    UINT64 offset;
    UINT64 sectorSize;
    KIRQL oldIrql;
    YUME_MEDIA_RESULT result;
    PMDL mdl;
    BOOLEAN locked;

    result = YumeMediaNotMapped;

    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = (PUCHAR)Disk->MediaBase;
    mediaSize = Disk->MediaSize;
    sectorSize = Disk->SectorSize;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    if (mediaBase == NULL) {
        return result;
    }

    if (DataLength == 0u) {
        return YumeMediaServed;
    }

    if (sectorSize == 0u || Lba > (MAXULONGLONG / sectorSize)) {
        return YumeMediaOutOfRange;
    }

    offset = Lba * sectorSize;
    if (offset > mediaSize || (UINT64)DataLength > (mediaSize - offset)) {
        return YumeMediaOutOfRange;
    }

    mdl = IoAllocateMdl(mediaBase + offset, DataLength, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return YumeMediaFaulted;
    }

    /* MmProbeAndLockPages 在缺页失败时抛出异常；锁失败时 MDL 由调用方直接
       释放，不能再调 MmUnlockPages。 */
    locked = FALSE;
    __try {
        MmProbeAndLockPages(
            mdl,
            KernelMode,
            Write ? IoModifyAccess : IoReadAccess);
        locked = TRUE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        locked = FALSE;
    }

    if (!locked) {
        IoFreeMdl(mdl);
        return YumeMediaFaulted;
    }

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

    MmUnlockPages(mdl);
    IoFreeMdl(mdl);
    return YumeMediaServed;
}
