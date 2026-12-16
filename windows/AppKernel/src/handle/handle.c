#include "handle/handle.h"

#define AK_HANDLE_INDEX_MASK 0x7FFFu
#define AK_HANDLE_GENERATION_MASK 0xFFFFu
#define AK_HANDLE_GENERATION_SHIFT 15u
#define AK_HANDLE_DISK_BIT 0x80000000u

C_ASSERT(AK_MAX_DISKS <= AK_HANDLE_INDEX_MASK);
C_ASSERT(AK_MAX_SESSIONS <= AK_HANDLE_INDEX_MASK);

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

static UINT32 AkHandleEncode(UINT32 index, UINT32 generation, AK_OBJECT_TYPE type)
{
    return AkHandleTypeBit(type) |
        ((generation & AK_HANDLE_GENERATION_MASK) << AK_HANDLE_GENERATION_SHIFT) |
        (index & AK_HANDLE_INDEX_MASK);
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
        if ((entry->Object != NULL) || (entry->Generation == AK_HANDLE_GENERATION_MASK)) {
            continue;
        }

        /* Never wrap a retired slot back to a previously issued handle. */
        entry->Generation += 1u;
        entry->Object = object;
        AkObjectAddRef(object);
        *out_handle = AkHandleEncode(index, entry->Generation, table->Type);
        ReleaseSRWLockExclusive(&table->Lock);
        return AK_STATUS_SUCCESS;
    }
    ReleaseSRWLockExclusive(&table->Lock);

    return AK_STATUS_INSUFFICIENT_RESOURCES;
}

static AK_HANDLE_ENTRY* AkHandleFindLocked(AK_HANDLE_TABLE* table, UINT32 handle)
{
    UINT32 index = handle & AK_HANDLE_INDEX_MASK;
    UINT32 generation = (handle >> AK_HANDLE_GENERATION_SHIFT) & AK_HANDLE_GENERATION_MASK;
    AK_HANDLE_ENTRY* entry;

    if ((AkHandleDecodeType(handle) != table->Type) || (index == 0u) ||
        (index >= table->Capacity) || (generation == 0u)) {
        return NULL;
    }
    entry = &table->Entries[index];
    return ((entry->Generation == generation) && (entry->Object != NULL)) ? entry : NULL;
}

AK_STATUS AkHandleLookup(
    AK_HANDLE_TABLE* table,
    UINT32 handle,
    AK_OBJECT_HEADER** out_object)
{
    AK_HANDLE_ENTRY* entry;

    if (out_object != NULL) {
        *out_object = NULL;
    }
    if ((table == NULL) || (out_object == NULL) || (handle == 0u)) {
        return AK_STATUS_INVALID_PARAMETER;
    }
    AcquireSRWLockShared(&table->Lock);
    entry = AkHandleFindLocked(table, handle);
    if (entry == NULL) {
        ReleaseSRWLockShared(&table->Lock);
        return AK_STATUS_NOT_FOUND;
    }

    AkObjectAddRef(entry->Object);
    *out_object = entry->Object;
    ReleaseSRWLockShared(&table->Lock);
    return AK_STATUS_SUCCESS;
}

void AkHandleRetire(
    AK_HANDLE_TABLE* table,
    UINT32 handle)
{
    AK_HANDLE_ENTRY* entry;
    AK_OBJECT_HEADER* object;

    if ((table == NULL) || (handle == 0u)) {
        return;
    }

    AcquireSRWLockExclusive(&table->Lock);
    entry = AkHandleFindLocked(table, handle);
    if (entry == NULL) {
        ReleaseSRWLockExclusive(&table->Lock);
        return;
    }

    object = entry->Object;
    entry->Object = NULL;
    ReleaseSRWLockExclusive(&table->Lock);

    /* The table held exactly one reference. External pins keep the object
       alive until they release it themselves. */
    AkObjectRelease(object);
}
