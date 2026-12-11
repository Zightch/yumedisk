#include "handle/handle.h"

#define AK_HANDLE_INDEX_MASK 0x7FFFu
#define AK_HANDLE_GENERATION_MASK 0xFFFFu
#define AK_HANDLE_GENERATION_SHIFT 15u
#define AK_HANDLE_DISK_BIT 0x80000000u
#define AK_HANDLE_MAX_GENERATION 0xFFFFu

#define AK_HANDLE_STATE_FREE 0
#define AK_HANDLE_STATE_LIVE 1
#define AK_HANDLE_STATE_DEAD 2

static UINT32 AkHandleTypeBit(AK_OBJECT_TYPE type)
{
    return (type == AkObjectTypeDisk) ? AK_HANDLE_DISK_BIT : 0u;
}

static AK_OBJECT_TYPE AkHandleDecodeType(UINT32 handle)
{
    return ((handle & AK_HANDLE_DISK_BIT) != 0u)
        ? AkObjectTypeDisk
        : AkObjectTypeSession;
}

static UINT32 AkHandleDecodeIndex(UINT32 handle)
{
    return handle & AK_HANDLE_INDEX_MASK;
}

static UINT32 AkHandleDecodeGeneration(UINT32 handle)
{
    return (handle >> AK_HANDLE_GENERATION_SHIFT) & AK_HANDLE_GENERATION_MASK;
}

static UINT32 AkHandleEncode(UINT32 index, UINT32 generation, AK_OBJECT_TYPE type)
{
    return AkHandleTypeBit(type) |
        ((generation & AK_HANDLE_GENERATION_MASK) << AK_HANDLE_GENERATION_SHIFT) |
        (index & AK_HANDLE_INDEX_MASK);
}

AK_STATUS AkHandleTableInitialize(
    AK_HANDLE_TABLE* table,
    UINT32 capacity,
    AK_OBJECT_TYPE type)
{
    UINT32 index;

    if ((table == NULL) || (capacity == 0u) || (capacity > AK_HANDLE_INDEX_MASK)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    (void)memset(table, 0, sizeof(*table));
    table->Entries = (AK_HANDLE_ENTRY*)AkAllocZero(
        (size_t)capacity * sizeof(table->Entries[0]));
    if (table->Entries == NULL) {
        return AK_STATUS_INSUFFICIENT_RESOURCES;
    }

    InitializeSRWLock(&table->Lock);
    table->Capacity = capacity;
    table->Type = (UINT32)type;

    for (index = 0u; index < capacity; ++index) {
        table->Entries[index].State = AK_HANDLE_STATE_FREE;
        table->Entries[index].Generation = 1u;
        table->Entries[index].Type = (UINT32)type;
    }

    return AK_STATUS_SUCCESS;
}

void AkHandleTableDestroy(AK_HANDLE_TABLE* table)
{
    if (table == NULL) {
        return;
    }

    AkFree(table->Entries);
    table->Entries = NULL;
    table->Capacity = 0u;
}

AK_STATUS AkHandleAllocate(
    AK_HANDLE_TABLE* table,
    AK_OBJECT_HEADER* object,
    UINT32* out_handle)
{
    UINT32 index;

    if ((table == NULL) || (object == NULL) || (out_handle == NULL)) {
        return AK_STATUS_INVALID_PARAMETER;
    }

    *out_handle = 0u;
    AcquireSRWLockExclusive(&table->Lock);
    for (index = 1u; index < table->Capacity; ++index) {
        AK_HANDLE_ENTRY* entry;

        entry = &table->Entries[index];
        if (AkAtomicRead(&entry->State) != AK_HANDLE_STATE_FREE) {
            continue;
        }

        entry->Object = object;
        entry->Type = table->Type;
        AkObjectAddRef(object);
        AkAtomicSet(&entry->State, AK_HANDLE_STATE_LIVE);
        *out_handle = AkHandleEncode(index, entry->Generation, (AK_OBJECT_TYPE)table->Type);
        ReleaseSRWLockExclusive(&table->Lock);
        return AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&table->Lock);

    return AK_STATUS_INSUFFICIENT_RESOURCES;
}

AK_STATUS AkHandleLookup(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_TYPE expected_type,
    AK_OBJECT_HEADER** out_object)
{
    UINT32 index;
    UINT32 generation;
    AK_HANDLE_ENTRY* entry;
    AK_OBJECT_HEADER* object;

    if (out_object != NULL) {
        *out_object = NULL;
    }
    if ((table == NULL) || (out_object == NULL) || (handle == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    if (AkHandleDecodeType(handle) != expected_type) {
        return AK_STATUS_NOT_FOUND;
    }

    index = AkHandleDecodeIndex(handle);
    generation = AkHandleDecodeGeneration(handle);
    if ((index == 0u) || (index >= table->Capacity) || (generation == 0u)) {
        return AK_STATUS_NOT_FOUND;
    }

    AcquireSRWLockShared(&table->Lock);
    entry = &table->Entries[index];
    object = entry->Object;
    if ((AkAtomicRead(&entry->State) != AK_HANDLE_STATE_LIVE) ||
        (entry->Type != (UINT32)expected_type) ||
        (entry->Generation != generation) ||
        (object == NULL)) {
        ReleaseSRWLockShared(&table->Lock);
        return AK_STATUS_NOT_FOUND;
    }

    AkObjectAddRef(object);
    ReleaseSRWLockShared(&table->Lock);

    *out_object = object;
    return AK_STATUS_SUCCESS;
}

void AkHandleRetire(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_TYPE expected_type)
{
    UINT32 index;
    UINT32 generation;
    AK_HANDLE_ENTRY* entry;
    AK_OBJECT_HEADER* object;

    if ((table == NULL) || (handle == 0u) ||
        (AkHandleDecodeType(handle) != expected_type)) {
        return;
    }

    index = AkHandleDecodeIndex(handle);
    generation = AkHandleDecodeGeneration(handle);
    if ((index == 0u) || (index >= table->Capacity) || (generation == 0u)) {
        return;
    }

    AcquireSRWLockExclusive(&table->Lock);
    entry = &table->Entries[index];
    if ((AkAtomicRead(&entry->State) != AK_HANDLE_STATE_LIVE) ||
        (entry->Type != (UINT32)expected_type) ||
        (entry->Generation != generation) ||
        (entry->Object == NULL)) {
        ReleaseSRWLockExclusive(&table->Lock);
        return;
    }

    object = entry->Object;
    entry->Object = NULL;
    if (entry->Generation >= AK_HANDLE_MAX_GENERATION) {
        /* A reused index would make an old handle resolve to a new object.
           Burn the slot instead of wrapping the generation. */
        entry->Generation = AK_HANDLE_MAX_GENERATION;
        AkAtomicSet(&entry->State, AK_HANDLE_STATE_DEAD);
    } else {
        entry->Generation += 1u;
        AkAtomicSet(&entry->State, AK_HANDLE_STATE_FREE);
    }
    ReleaseSRWLockExclusive(&table->Lock);

    /* The table held exactly one reference. External pins keep the object
       alive until they release it themselves. */
    AkObjectRelease(object);
}
