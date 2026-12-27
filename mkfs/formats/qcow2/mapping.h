#ifndef YUMEDISK_MAPPING_H
#define YUMEDISK_MAPPING_H

#include <img/img_status.h>

#include <stdint.h>

#define L1_OFFSET_MASK 0x00fffffffffffe00ULL
#define L1_RESERVED_MASK 0x7f000000000001ffULL
#define L2_OFFSET_MASK 0x00fffffffffffe00ULL
#define L2_STD_RESERVED_MASK 0x3f000000000001feULL
#define L2_FLAG_ZERO 0x1ULL
#define L2_FLAG_COMPRESSED (1ULL << 62)
#define L2_FLAG_COPIED (1ULL << 63)

typedef enum l2_kind {
    L2_UNALLOCATED = 0,
    L2_NORMAL = 1,
    L2_ZERO = 2,
    L2_COMPRESSED = 3
} l2_kind;

typedef struct l2_entry {
    l2_kind kind;
    uint64_t host_offset;
    int copied;
} l2_entry;

img_status l1_decode(uint64_t raw, int* has_l2, uint64_t* l2_offset, int* copied);
img_status l2_decode(uint64_t raw, l2_entry* out_entry);
img_status l2_decode_supported(uint64_t raw, l2_entry* out_entry);

/* A normal or zero-allocated descriptor owns its host cluster. */
int l2_entry_owns_cluster(const l2_entry* entry);

uint64_t l1_encode(uint64_t l2_offset, int copied);
uint64_t l2_encode_normal(uint64_t data_offset, int copied);
uint64_t l2_encode_zero(uint64_t data_offset, int copied);

#endif
