#include "geometry.h"

#include "endian.h"

int geometry_init(uint32_t cluster_bits, cluster_geometry* out)
{
    uint64_t cluster_size;

    if (out == NULL) {
        return 0;
    }
    if ((cluster_bits < MIN_CLUSTER_BITS) || (cluster_bits > MAX_CLUSTER_BITS)) {
        return 0;
    }
    cluster_size = 1ULL << cluster_bits;
    out->cluster_bits = cluster_bits;
    out->cluster_size = cluster_size;
    out->l2_entries = cluster_size / 8U;
    out->l2_coverage = cluster_size * (cluster_size / 8U);
    out->refcount_block_entries = (cluster_size * 8U) / REFCOUNT_BITS_PHASE1;
    out->refcount_table_entries = cluster_size / 8U;
    return 1;
}

int geometry_l1_size(const cluster_geometry* geometry, uint64_t virtual_size, uint64_t* out_l1_size)
{
    uint64_t quotient;
    uint64_t remainder;
    uint64_t l1_size;

    if ((geometry == NULL) || (out_l1_size == NULL) || (virtual_size == 0U) ||
        (geometry->l2_coverage == 0U)) {
        return 0;
    }
    quotient = virtual_size / geometry->l2_coverage;
    remainder = virtual_size % geometry->l2_coverage;
    if (quotient == UINT64_MAX) {
        return 0;
    }
    l1_size = quotient + ((remainder != 0U) ? 1U : 0U);
    if ((l1_size == 0U) || (l1_size > (MAX_L1_BYTES / 8U))) {
        return 0;
    }
    *out_l1_size = l1_size;
    return 1;
}

int plan_blank_layout(
    const cluster_geometry* geometry,
    uint64_t virtual_size,
    layout_plan* out_plan)
{
    uint64_t cluster_size;
    uint64_t entries_per_block;
    uint64_t entries_per_table;
    uint64_t l1_size;
    uint64_t l1_bytes;
    uint64_t l1_clusters;
    uint64_t table_clusters = 1U;
    uint64_t block_count = 1U;
    uint64_t total_clusters = 0U;
    uint64_t table_bytes;
    uint64_t file_size;
    uint64_t offset;
    unsigned int iteration;

    if ((geometry == NULL) || (out_plan == NULL)) {
        return 0;
    }
    cluster_size = geometry->cluster_size;
    entries_per_block = geometry->refcount_block_entries;
    entries_per_table = geometry->refcount_table_entries;
    if ((cluster_size == 0U) || (entries_per_block == 0U) || (entries_per_table == 0U)) {
        return 0;
    }
    if (!geometry_l1_size(geometry, virtual_size, &l1_size)) {
        return 0;
    }
    if (!checked_mul_u64(l1_size, 8U, &l1_bytes)) {
        return 0;
    }
    l1_clusters = (l1_bytes / cluster_size) + (((l1_bytes % cluster_size) != 0U) ? 1U : 0U);
    if (l1_clusters == 0U) {
        return 0;
    }

    for (iteration = 0U; iteration < 128U; ++iteration) {
        uint64_t next_blocks;
        uint64_t next_tables;

        /* N = 1 + T + B + l1_clusters */
        if (!checked_add_u64(1U, table_clusters, &total_clusters) ||
            !checked_add_u64(total_clusters, block_count, &total_clusters) ||
            !checked_add_u64(total_clusters, l1_clusters, &total_clusters)) {
            return 0;
        }
        next_blocks = (total_clusters / entries_per_block) +
            (((total_clusters % entries_per_block) != 0U) ? 1U : 0U);
        if (next_blocks == 0U) {
            return 0;
        }
        next_tables = (next_blocks / entries_per_table) +
            (((next_blocks % entries_per_table) != 0U) ? 1U : 0U);
        if (next_tables == 0U) {
            return 0;
        }
        if (!checked_mul_u64(next_tables, cluster_size, &table_bytes) ||
            (table_bytes > MAX_REFCOUNT_TABLE_BYTES)) {
            return 0;
        }
        if ((next_blocks == block_count) && (next_tables == table_clusters)) {
            break;
        }
        block_count = next_blocks;
        table_clusters = next_tables;
        if (iteration == 127U) {
            return 0;
        }
    }

    if (!checked_add_u64(1U, table_clusters, &total_clusters) ||
        !checked_add_u64(total_clusters, block_count, &total_clusters) ||
        !checked_add_u64(total_clusters, l1_clusters, &total_clusters)) {
        return 0;
    }
    if (!checked_mul_u64(table_clusters, cluster_size, &table_bytes) ||
        (table_bytes > MAX_REFCOUNT_TABLE_BYTES)) {
        return 0;
    }
    if (!checked_mul_u64(total_clusters, cluster_size, &file_size) ||
        (file_size >= HOST_OFFSET_LIMIT) || (file_size > (uint64_t)INT64_MAX)) {
        return 0;
    }
    table_bytes = table_clusters * cluster_size;
    if (table_bytes >= HOST_OFFSET_LIMIT) {
        return 0;
    }

    if (!checked_mul_u64(1U, cluster_size, &offset)) {
        return 0;
    }
    out_plan->refcount_table_offset = offset;
    if (!checked_add_u64(1U, table_clusters, &offset) ||
        !checked_mul_u64(offset, cluster_size, &offset) ||
        (offset >= HOST_OFFSET_LIMIT)) {
        return 0;
    }
    out_plan->refcount_blocks_offset = offset;
    {
        uint64_t blocks_bytes;

        if (!checked_mul_u64(block_count, cluster_size, &blocks_bytes) ||
            !checked_add_u64(offset, blocks_bytes, &offset) ||
            (offset >= HOST_OFFSET_LIMIT)) {
            return 0;
        }
    }
    out_plan->l1_table_offset = offset;
    if (!checked_add_u64(offset, l1_bytes, &offset) ||
        (offset > file_size)) {
        return 0;
    }

    out_plan->l1_size = l1_size;
    out_plan->l1_clusters = l1_clusters;
    out_plan->refcount_table_clusters = table_clusters;
    out_plan->refcount_block_count = block_count;
    out_plan->total_clusters = total_clusters;
    out_plan->file_size_bytes = file_size;
    return 1;
}
