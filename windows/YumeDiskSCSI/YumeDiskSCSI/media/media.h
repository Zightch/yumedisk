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

/* Lock every page of a mapped media view and return the descriptors that hold
   them. One MDL describes at most 4 GiB - 1, so a larger view is split into
   page-aligned chunks (YUMEDISK_MEDIA_MDL_CHUNK_BYTES) and each chunk is
   locked separately. On failure every chunk locked so far is released and the
   outputs are left NULL/0. */
NTSTATUS
DiskMediaLockView(
    _In_ PVOID Base,
    _In_ UINT64 Length,
    _Outptr_result_maybenull_ PMDL** MediaMdls,
    _Out_ ULONG* MediaMdlCount
);

/* Release the chunks returned by DiskMediaLockView. */
VOID
DiskMediaReleaseView(
    _In_opt_ PMDL* MediaMdls,
    _In_ ULONG MediaMdlCount
);

/* Copy a request between an SRB buffer and the media view. The caller either
   holds the whole view locked (inline HwStartIo path) or runs in the
   PASSIVE_LEVEL media worker for a pageable large-file view. */
YUME_MEDIA_RESULT
DiskMediaTransferLocked(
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
