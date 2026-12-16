#include "common/internal.h"

#include <stdlib.h>

HANDLE AkCreateManualEvent(void)
{
    return CreateEventW(NULL, TRUE, FALSE, NULL);
}

HANDLE AkStartThread(LPTHREAD_START_ROUTINE entry, void* context)
{
    return CreateThread(NULL, 0u, entry, context, 0u, NULL);
}

void* AkAllocZero(size_t size)
{
    return calloc(1u, size == 0u ? 1u : size);
}

void AkFree(void* memory)
{
    free(memory);
}
