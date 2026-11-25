#pragma once

#include "..\core\defs.h"

/* Serve every transfer up to the adapter's maximum in place. The pageable
   media view is copied by the per-disk PASSIVE_LEVEL worker; keeping it there
   avoids the userspace round trip that dominated the Q1 rows. */
#define YUMEDISK_MEDIA_DIRECT_MAX_BYTES YUMEDISK_SCSI_MAX_TRANSFER_BYTES

/* How a direct transfer relates to the mapped view. */
typedef enum _YUME_MEDIA_RESULT {
    YumeMediaNotMapped = 0,
    YumeMediaServed = 1,
    YumeMediaOutOfRange = 2,
    /* 视图里的页无法锁定：介质离线、文件系统错误或 section 被撤销。 */
    YumeMediaFaulted = 3
} YUME_MEDIA_RESULT;

/* Copy a request between an SRB buffer and the mapped media view. The caller
   runs in the PASSIVE_LEVEL media worker. The view stays pageable: the copy
   range is probed and locked for the duration of the copy, and a lock failure
   is reported as YumeMediaFaulted instead of escaping as an exception. */
YUME_MEDIA_RESULT
DiskMediaTransfer(
    _In_ PYUME_DISK Disk,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _Inout_updates_bytes_(DataLength) PUCHAR DataBuffer,
    _In_ BOOLEAN Write
);

/* 初始化每个 target 的直写队列和建线程 work item；线程等到该盘拿到
   section 视图后才按需创建。 */
VOID
DiskInitializeMediaWorker(
    _In_ PVOID DeviceExtension
);

/* 为指定 target 按需启动直写 worker。建线程交给 work item，所以调用者
   可以在 DISPATCH_LEVEL；线程就绪前直写回落到 AppKernel 的批量路径。 */
VOID
DiskStartMediaWorker(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId
);

VOID
DiskShutdownMediaWorker(
    _In_ PVOID DeviceExtension
);

/* reset/abort：把该 target 还没开始处理的直接媒体请求从队列里摘出来，由
   调用方在锁外按给定状态完成。Instance 为 0 时摘除所有实例的请求。 */
VOID
DiskCancelQueuedMediaRequests(
    _In_ PVOID DeviceExtension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance,
    _In_ NTSTATUS Status
);

/* Serve a read or write SRB straight from the mapped media view. The copy is
   queued to the target's media worker and completed there. FALSE means no
   view is mapped (or the transfer is larger than the direct limit, the write
   queue is paused, or the worker is not running) and the caller keeps the
   batch path. */
BOOLEAN
DiskMediaTryServe(
    _In_ PVOID DeviceExtension,
    _In_ PSTORAGE_REQUEST_BLOCK Srb,
    _In_ UCHAR TargetId,
    _In_ UINT64 Lba,
    _In_ ULONG DataLength,
    _In_ BOOLEAN Write
);
