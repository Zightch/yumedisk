#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Flush / 弹出 worker：常驻线程、请求完成与取消，以及两个生产者
   （SYNCHRONIZE CACHE 和 START STOP UNIT 弹出）。排水位与 StopPending ack
   分别在 drain.h / stop.h。 */

VOID
DiskInitializeFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
);

VOID
DiskShutdownFlushWorker(
    _In_ PDEVICE_CONTEXT Extension
);

BOOLEAN
DiskQueueFlushSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
);

/* START STOP UNIT(LoEj=1) 的 SRB：排空在途写 → 交付 StopPending →
   等 AdoptStagingAck（上限 3 秒）→ 按结果完成。 */
BOOLEAN
DiskQueueAdoptEjectSrb(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Srb,
    _In_ ULONG TargetId
);
