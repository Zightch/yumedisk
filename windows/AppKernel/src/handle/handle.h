#pragma once

#include "common/internal.h"

typedef enum AK_OBJECT_TYPE {
    AkObjectTypeSession = 1,
    AkObjectTypeDisk = 2
} AK_OBJECT_TYPE;

/* Zeroed storage. Generation counts issued handles, including the live one. */
typedef struct AK_HANDLE_ENTRY {
    AK_OBJECT_HEADER* Object;
    UINT32 Generation;
} AK_HANDLE_ENTRY;

typedef struct AK_HANDLE_TABLE {
    SRWLOCK Lock;
    AK_HANDLE_ENTRY* Entries;
    UINT32 Capacity;
    AK_OBJECT_TYPE Type;
} AK_HANDLE_TABLE;

#define AK_HANDLE_TABLE_INIT(entries, type) \
    { SRWLOCK_INIT, (entries), (UINT32)ARRAYSIZE(entries), (type) }

AK_STATUS AkHandleAllocate(
    AK_HANDLE_TABLE* table,
    AK_OBJECT_HEADER* object,
    UINT32* out_handle);

/* Increments the object's reference count on success. */
AK_STATUS AkHandleLookup(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_HEADER** out_object);

/* Drops the table's reference. Safe to call once per live handle. */
void AkHandleRetire(
    AK_HANDLE_TABLE* table,
    UINT32 handle);
