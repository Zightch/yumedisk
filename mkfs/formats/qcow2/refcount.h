#ifndef YUMEDISK_REFCOUNT_H
#define YUMEDISK_REFCOUNT_H

#include <img/img_status.h>

#include <stdint.h>

#define REFT_RESERVED_MASK 0x1ffULL

img_status refcount_table_entry_decode(uint64_t raw, uint64_t* block_offset);
uint64_t refcount_table_entry_encode(uint64_t block_offset);
uint16_t refcount_block_get(const uint8_t* block, uint64_t index);
void refcount_block_set(uint8_t* block, uint64_t index, uint16_t value);

#endif
