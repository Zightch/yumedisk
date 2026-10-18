#pragma once

#include "disk/internal.h"

DWORD WINAPI AkDiskWriteWorkerThreadProc(
    LPVOID context);

UINT32 AkDiskComputeWriteWorkerSlotCount(
    const AK_DISK* disk,
    UINT32 worker_index);
