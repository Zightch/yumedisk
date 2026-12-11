/*++
    core/memory.c - tagged non-paged allocation helpers.
--*/

#include "defs.h"
#include "memory.h"

PVOID
ControlAllocate(
    _In_ SIZE_T Bytes,
    _In_ ULONG Tag)
{
    if (Bytes == 0) {
        return NULL;
    }

    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, Tag);
}

VOID
ControlFree(
    _In_ PVOID Memory)
{
    if (Memory != NULL) {
        ExFreePool(Memory);
    }
}
