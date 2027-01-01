#ifndef YUMEDISK_DISK_H
#define YUMEDISK_DISK_H

#include "../common/plugin_sync.h"
#include "geometry.h"
#include "header.h"

#include <stdint.h>
#include <stdio.h>

typedef struct image_disk image_disk;

typedef struct backing_source {
    backing_format_kind format;
    image_disk* qcow2;
    FILE* raw_stream;
    uint64_t raw_size;
} backing_source;

struct image_disk {
    FILE* stream;
    int read_only;
    image_header header;
    cluster_geometry geometry;
    uint64_t* refcount_table;
    uint64_t refcount_table_capacity;
    uint64_t refcount_table_clusters;
    uint64_t refcount_table_offset;
    uint64_t scan_block_index;
    uint64_t scan_entry_index;
    uint8_t* cluster_buf;
    uint8_t* refcount_buf;
    backing_source backing;
    img_plugin_lock lock;
};

#endif
