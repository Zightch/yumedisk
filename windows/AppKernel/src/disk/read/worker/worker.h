#pragma once

#include "disk/internal.h"

DWORD WINAPI AkDiskReadWorkerThreadProc(
    LPVOID context);

UINT32 AkDiskComputeReadWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index);
