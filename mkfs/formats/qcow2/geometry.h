#ifndef YUMEDISK_GEOMETRY_H
#define YUMEDISK_GEOMETRY_H

#include <stdint.h>

#define MIN_CLUSTER_BITS 9u
#define MAX_CLUSTER_BITS 21u
#define MAX_L1_BYTES (32u * 1024u * 1024u)
#define MAX_REFCOUNT_TABLE_BYTES (8u * 1024u * 1024u)
#define HOST_OFFSET_LIMIT (1ULL << 56)
#define REFCOUNT_ORDER_PHASE1 4u
#define REFCOUNT_BITS_PHASE1 16u
#define HEADER_V3_MIN_SIZE 104u
#define HEADER_V3_SIZE 112u

typedef struct cluster_geometry {
    uint32_t cluster_bits;
    uint64_t cluster_size;
    uint64_t l2_entries;
    uint64_t l2_coverage;
    uint64_t refcount_block_entries;
    uint64_t refcount_table_entries;
} cluster_geometry;

typedef struct layout_plan {
    uint64_t l1_size;
    uint64_t refcount_table_clusters;
    uint64_t refcount_block_count;
    uint64_t total_clusters;
    uint64_t refcount_table_offset;
    uint64_t refcount_blocks_offset;
    uint64_t l1_table_offset;
    uint64_t file_size_bytes;
} layout_plan;

int geometry_init(uint32_t cluster_bits, cluster_geometry* out);
int geometry_l1_size(const cluster_geometry* geometry, uint64_t virtual_size, uint64_t* out_l1_size);
int geometry_l1_clusters(const cluster_geometry* geometry, uint64_t l1_size, uint64_t* out_clusters);
void geometry_l2_location(
    const cluster_geometry* geometry,
    uint64_t cluster_index,
    uint64_t* l1_index,
    uint64_t* l2_index);
int plan_blank_layout(
    const cluster_geometry* geometry,
    uint64_t virtual_size,
    layout_plan* out_plan);

#endif
