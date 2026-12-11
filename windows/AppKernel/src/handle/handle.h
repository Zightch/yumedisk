#pragma once

#include "common/internal.h"

typedef enum AK_OBJECT_TYPE {
    AkObjectTypeNone = 0,
    AkObjectTypeSession = 1,
    AkObjectTypeDisk = 2
} AK_OBJECT_TYPE;

typedef struct AK_HANDLE_ENTRY {
    AK_OBJECT_HEADER* Object;
    UINT32 Generation;
    volatile LONG State;
    UINT32 Type;
} AK_HANDLE_ENTRY;

typedef struct AK_HANDLE_TABLE {
    SRWLOCK Lock;
    AK_HANDLE_ENTRY* Entries;
    UINT32 Capacity;
    UINT32 Type;
} AK_HANDLE_TABLE;

AK_STATUS AkHandleTableInitialize(
    AK_HANDLE_TABLE* table,
    UINT32 capacity,
    AK_OBJECT_TYPE type);

void AkHandleTableDestroy(AK_HANDLE_TABLE* table);

AK_STATUS AkHandleAllocate(
    AK_HANDLE_TABLE* table,
    AK_OBJECT_HEADER* object,
    UINT32* out_handle);

/* Increments the object's reference count on success. */
AK_STATUS AkHandleLookup(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_TYPE expected_type,
    AK_OBJECT_HEADER** out_object);

/* Drops the table's reference. Safe to call once per live handle. */
void AkHandleRetire(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_TYPE expected_type);
