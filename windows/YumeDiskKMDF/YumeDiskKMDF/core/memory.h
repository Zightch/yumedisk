#pragma once

#include "defs.h"

/* Tagged non-paged allocation. ExAllocatePool2 zeroes the block. */
PVOID
ControlAllocate(
    _In_ SIZE_T Bytes,
    _In_ ULONG Tag);

VOID
ControlFree(
    _In_ PVOID Memory);
