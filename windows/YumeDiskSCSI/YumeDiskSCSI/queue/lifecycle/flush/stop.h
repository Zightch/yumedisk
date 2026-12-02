#pragma once

#include "..\\..\\..\\core\\protocol.h"

/* 弹出路径的第二段等待：交付 StopPending 并等应用回 AdoptStagingAck。
   排空本身在 drain.h，stop 只处理接管 ack 与 latch 清理。 */

BOOLEAN
DiskWaitStopAck(
    _In_ PDEVICE_CONTEXT Extension,
    _In_ ULONG TargetId,
    _In_ UINT64 Instance
);
