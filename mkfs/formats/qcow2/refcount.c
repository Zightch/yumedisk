#include "refcount.h"

#include "endian.h"

img_status refcount_table_entry_decode(uint64_t raw, uint64_t* block_offset)
{
    if ((raw & REFT_RESERVED_MASK) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (block_offset != NULL) {
        *block_offset = raw;
    }
    return IMG_STATUS_OK;
}

uint64_t refcount_table_entry_encode(uint64_t block_offset)
{
    return block_offset & ~REFT_RESERVED_MASK;
}

void refcount_location(
    const cluster_geometry* geometry,
    uint64_t cluster_index,
    uint64_t* block_index,
    uint64_t* entry_index)
{
    uint64_t entries_per_block = geometry->refcount_block_entries;

    *block_index = cluster_index / entries_per_block;
    *entry_index = cluster_index % entries_per_block;
}

int refcount_cluster_index(
    const cluster_geometry* geometry,
    uint64_t block_index,
    uint64_t entry_index,
    uint64_t* out_cluster)
{
    uint64_t base;

    if (!checked_mul_u64(block_index, geometry->refcount_block_entries, &base) ||
        !checked_add_u64(base, entry_index, out_cluster)) {
        return 0;
    }
    return 1;
}

uint16_t refcount_block_get(const uint8_t* block, uint64_t index)
{
    return read_be16(block + (index * 2U));
}

void refcount_block_set(uint8_t* block, uint64_t index, uint16_t value)
{
    write_be16(block + (index * 2U), value);
}
