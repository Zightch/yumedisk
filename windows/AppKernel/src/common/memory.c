#include "common/internal.h"

#include <stdlib.h>

void* AkAllocZero(size_t size)
{
    void* memory;

    if (size == 0u) {
        size = 1u;
    }

    memory = calloc(1u, size);
    return memory;
}

void AkFree(void* memory)
{
    free(memory);
}
