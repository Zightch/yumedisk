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
    PVOID memory;

    if (Bytes == 0) {
        return NULL;
    }

    memory = ExAllocatePoolWithTag(NonPagedPoolNx, Bytes, Tag);
    if (memory != NULL) {
        RtlZeroMemory(memory, Bytes);
    }

    return memory;
}

VOID
ControlFree(
    _In_ PVOID Memory)
{
    if (Memory != NULL) {
        ExFreePool(Memory);
    }
}
