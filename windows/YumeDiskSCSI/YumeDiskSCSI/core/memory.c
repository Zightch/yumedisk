/*++
    core/memory.c - 非分页池分配。DISPATCH 安全。
--*/

#include "memory.h"

PVOID
YdAlloc(
    _In_ SIZE_T Bytes,
    _In_ ULONG Tag)
{
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, Tag);
}

VOID
YdFree(
    _In_ PVOID Ptr)
{
    if (Ptr != NULL) {
        ExFreePool(Ptr);
    }
}
