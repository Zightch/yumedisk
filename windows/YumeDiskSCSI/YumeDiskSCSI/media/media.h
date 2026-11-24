#pragma once

#include "..\core\defs.h"

/* Serve every transfer up to the adapter's maximum in place. The pageable
   media view is copied by the PASSIVE_LEVEL worker; keeping it there avoids
   the userspace round trip that dominated the Q1 rows. */
#define YUMEDISK_MEDIA_DIRECT_MAX_BYTES YUMEDISK_SCSI_MAX_TRANSFER_BYTES

/* How a direct transfer relates to the mapped view. */
typedef enum _YUME_MEDIA_RESULT {
    YumeMediaNotMapped = 0,
    YumeMediaServed = 1,
    YumeMediaOutOfRange = 2
} YUME_MEDIA_RESULT;

/* Copy a request between an SRB buffer and the mapped media view. The caller
   runs in the PASSIVE_LEVEL media worker; the view stays pageable. */
YUME_MEDIA_RESULT
DiskMediaTransfer(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _Inout_updates_bytes_(DataLength) PUCHAR DataBuffer,
    _In_ BOOLEAN Write
);

VOID
DiskInitializeMediaWorker(
    _In_ PVOID DeviceExtension
);

VOID
DiskShutdownMediaWorker(
    _In_ PVOID DeviceExtension
);

/* Serve a read or write SRB straight from the mapped media view. A locked
   view is copied inline in HwStartIo; a pageable large-file view is queued to
   the media worker and completed there. FALSE means no view is mapped (or the
   transfer is larger than the direct limit) and the caller keeps the batch
   path. */
BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
);
