#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* Flush 的排水位检查：只等编号不大于水位、且已进入批量写队列或直接媒体
   队列的写结束。worker 用它决定 SYNCHRONIZE CACHE 何时可以完成。 */

BOOLEAN
DiskWaitFlushDrained(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 WatermarkEventId,
    _In_ ULONG TimeoutMs
);
