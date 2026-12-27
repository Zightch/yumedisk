#ifndef YUMEDISK_HEADER_H
#define YUMEDISK_HEADER_H

#include "backing.h"
#include "geometry.h"

#include <img/img_status.h>

#include <stdint.h>
#include <stdio.h>

#define MAGIC 0x514649fbu
#define VERSION_3 3u

#define EXT_END 0x00000000u
#define EXT_BACKING_FORMAT 0xe2792acau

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

/* Write the fields changed by resize and refcount table growth (header bytes
 * [24, 64)) in one operation. */
img_status header_write_resize_fields(FILE* stream, const image_header* header);

#endif
