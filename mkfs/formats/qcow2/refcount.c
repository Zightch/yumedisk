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

uint16_t refcount_block_get(const uint8_t* block, uint64_t index)
{
    return read_be16(block + (index * 2U));
}

void refcount_block_set(uint8_t* block, uint64_t index, uint16_t value)
{
    write_be16(block + (index * 2U), value);
}
