#include "media.h"

#include "..\core\memory.h"
#include "..\core\protocol.h"

/* The media view is pageable for every section, file or memory. All direct
   SRBs are copied by the PASSIVE_LEVEL media worker; MediaBase is the only
   common precondition. */

/* Copy between an SRB buffer and the mapped view. The caller already holds the
   disk rundown, so the view cannot be unmapped while this runs. */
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

    result = YumeMediaNotMapped;

    KeAcquireSpinLock(&Disk->BufferLock, &oldIrql);
    mediaBase = (PUCHAR)Disk->MediaBase;
    mediaSize = Disk->MediaSize;
    sectorSize = Disk->SectorSize;
    KeReleaseSpinLock(&Disk->BufferLock, oldIrql);

    if (mediaBase != NULL) {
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
