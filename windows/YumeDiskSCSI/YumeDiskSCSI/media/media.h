#pragma once

#include "..\core\defs.h"

/* Serve every transfer up to the adapter's maximum in place. The pages are
   locked, so even a 1 MiB copy is a plain memory copy; keeping it here avoids
   the userspace round trip that dominated the Q1 rows. */
#define YUMEDISK_MEDIA_DIRECT_MAX_BYTES YUMEDISK_SCSI_MAX_TRANSFER_BYTES

/* How a direct transfer relates to the mapped view. */
typedef enum _YUME_MEDIA_RESULT {
    YumeMediaNotMapped = 0,
    YumeMediaServed = 1,
    YumeMediaOutOfRange = 2
} YUME_MEDIA_RESULT;

/* Serve a read or write SRB straight from the mapped media view. The view is
   backed by locked pages (see DiskHandleCreateDisk), so the copy is safe in
   HwStartIo and the SRB is completed before this returns. FALSE means no view
   is mapped (or the transfer is larger than the direct limit) and the caller
   keeps the batch path. */
BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
);
