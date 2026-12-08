#pragma once

#include <wdf.h>

/*
 * Tagged non-paged allocation, always zeroed, so callers never hand a
 * partially filled structure across a trust boundary.
 */
PVOID
ControlAllocate(
    _In_ SIZE_T Bytes,
    _In_ ULONG Tag);

VOID
ControlFree(
    _In_ PVOID Memory);
