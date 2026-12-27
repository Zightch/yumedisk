#ifndef YUMEDISK_HEADER_H
#define YUMEDISK_HEADER_H

#include "backing.h"
#include "geometry.h"

#include <img/img_status.h>

#include <stdint.h>
#include <stdio.h>

#define MAGIC 0x514649fbu
#define VERSION_3 3u

#define INCOMPAT_DIRTY (1ULL << 0)
#define INCOMPAT_CORRUPT (1ULL << 1)
#define INCOMPAT_EXTERNAL_DATA (1ULL << 2)
#define INCOMPAT_COMPRESSION_TYPE (1ULL << 3)
#define INCOMPAT_EXTENDED_L2 (1ULL << 4)
#define COMPAT_LAZY_REFCOUNTS (1ULL << 0)
#define AUTOCLEAR_BITMAPS (1ULL << 0)
#define AUTOCLEAR_RAW_EXTERNAL_DATA (1ULL << 1)

typedef struct image_header {
    uint64_t backing_file_offset;
    uint32_t backing_file_size;
    uint32_t cluster_bits;
    uint64_t virtual_size;
    uint32_t crypt_method;
    uint32_t l1_size;
    uint64_t l1_table_offset;
    uint64_t refcount_table_offset;
    uint32_t refcount_table_clusters;
    uint32_t nb_snapshots;
    uint64_t snapshots_offset;
    uint64_t incompatible_features;
    uint64_t compatible_features;
    uint64_t autoclear_features;
    uint32_t refcount_order;
    uint32_t header_length;
    uint8_t compression_type;
    backing_reference backing;
} image_header;

img_status header_read(
    FILE* stream,
    uint64_t file_size,
    image_header* out_header,
    cluster_geometry* out_geometry);

void header_encode(const image_header* header, uint8_t out_bytes[HEADER_V3_SIZE]);

#endif
