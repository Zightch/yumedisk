#include "validate.h"

#include "endian.h"
#include "io.h"
#include "mapping.h"
#include "refcount.h"

#include <stdlib.h>
#include <string.h>

typedef struct l2_ref {
    uint64_t offset;
    uint64_t refs;
} l2_ref;

typedef struct l2_ref_vector {
    l2_ref* items;
    size_t count;
    size_t capacity;
} l2_ref_vector;

typedef struct usage_entry {
    uint64_t cluster;
    uint64_t count;
} usage_entry;

typedef struct usage_vector {
    usage_entry* items;
    size_t count;
    size_t capacity;
} usage_vector;

typedef struct u64_vector {
    uint64_t* items;
    size_t count;
    size_t capacity;
} u64_vector;

static int ranges_overlap(
    uint64_t left_start,
    uint64_t left_length,
    uint64_t right_start,
    uint64_t right_length)
{
    uint64_t left_end;
    uint64_t right_end;

    if (!checked_add_u64(left_start, left_length, &left_end) ||
        !checked_add_u64(right_start, right_length, &right_end)) {
        return 1;
    }
    return (left_start < right_end) && (right_start < left_end);
}

static int cluster_in_range(uint64_t cluster, uint64_t start, uint64_t length)
{
    uint64_t end;

    if (!checked_add_u64(start, length, &end)) {
        return 1;
    }
    return (cluster >= start) && (cluster < end);
}

static int compare_u64(const void* lhs, const void* rhs)
{
    const uint64_t left = *(const uint64_t*)lhs;
    const uint64_t right = *(const uint64_t*)rhs;

    if (left < right) {
        return -1;
    }
    if (left > right) {
        return 1;
    }
    return 0;
}

static int compare_l2_ref(const void* lhs, const void* rhs)
{
    const l2_ref* left = (const l2_ref*)lhs;
    const l2_ref* right = (const l2_ref*)rhs;

    if (left->offset < right->offset) {
        return -1;
    }
    if (left->offset > right->offset) {
        return 1;
    }
    return 0;
}

static int compare_usage(const void* lhs, const void* rhs)
{
    const usage_entry* left = (const usage_entry*)lhs;
    const usage_entry* right = (const usage_entry*)rhs;

    if (left->cluster < right->cluster) {
        return -1;
    }
    if (left->cluster > right->cluster) {
        return 1;
    }
    return 0;
}

static int u64_contains(const uint64_t* items, size_t count, uint64_t value)
{
    size_t low = 0U;
    size_t high = count;

    while (low < high) {
        size_t mid = low + ((high - low) / 2U);

        if (items[mid] == value) {
            return 1;
        }
        if (items[mid] < value) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return 0;
}

static img_status u64_push(u64_vector* vector, uint64_t value)
{
    if (vector->count == vector->capacity) {
        size_t next_capacity = (vector->capacity == 0U) ? 16U : (vector->capacity * 2U);
        uint64_t* next_items;

        if (next_capacity < vector->capacity) {
            return IMG_STATUS_NO_MEMORY;
        }
        next_items = (uint64_t*)realloc(vector->items, next_capacity * sizeof(uint64_t));
        if (next_items == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        vector->items = next_items;
        vector->capacity = next_capacity;
    }
    vector->items[vector->count] = value;
    vector->count += 1U;
    return IMG_STATUS_OK;
}

static img_status l2_ref_push(l2_ref_vector* vector, uint64_t offset)
{
    if (vector->count == vector->capacity) {
        size_t next_capacity = (vector->capacity == 0U) ? 16U : (vector->capacity * 2U);
        l2_ref* next_items;

        if (next_capacity < vector->capacity) {
            return IMG_STATUS_NO_MEMORY;
        }
        next_items = (l2_ref*)realloc(vector->items, next_capacity * sizeof(l2_ref));
        if (next_items == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        vector->items = next_items;
        vector->capacity = next_capacity;
    }
    vector->items[vector->count].offset = offset;
    vector->items[vector->count].refs = 1U;
    vector->count += 1U;
    return IMG_STATUS_OK;
}

static img_status usage_push(usage_vector* vector, uint64_t cluster, uint64_t count)
{
    if (vector->count == vector->capacity) {
        size_t next_capacity = (vector->capacity == 0U) ? 32U : (vector->capacity * 2U);
        usage_entry* next_items;

        if (next_capacity < vector->capacity) {
            return IMG_STATUS_NO_MEMORY;
        }
        next_items = (usage_entry*)realloc(
            vector->items,
            next_capacity * sizeof(usage_entry));
        if (next_items == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        vector->items = next_items;
        vector->capacity = next_capacity;
    }
    vector->items[vector->count].cluster = cluster;
    vector->items[vector->count].count = count;
    vector->count += 1U;
    return IMG_STATUS_OK;
}

static int usage_find(const usage_entry* items, size_t count, uint64_t cluster, uint64_t* out)
{
    size_t low = 0U;
    size_t high = count;

    while (low < high) {
        size_t mid = low + ((high - low) / 2U);

        if (items[mid].cluster == cluster) {
            *out = items[mid].count;
            return 1;
        }
        if (items[mid].cluster < cluster) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return 0;
}

static int l2_offset_contains(const l2_ref* items, size_t count, uint64_t offset)
{
    size_t low = 0U;
    size_t high = count;

    while (low < high) {
        size_t mid = low + ((high - low) / 2U);

        if (items[mid].offset == offset) {
            return 1;
        }
        if (items[mid].offset < offset) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return 0;
}

static int host_cluster_offset_valid(
    uint64_t offset,
    const cluster_geometry* geometry,
    uint64_t file_size)
{
    uint64_t cluster_size = geometry->cluster_size;

    if ((offset % cluster_size) != 0U) {
        return 0;
    }
    if ((offset < cluster_size) || (offset >= HOST_OFFSET_LIMIT)) {
        return 0;
    }
    if ((offset > file_size) || ((file_size - offset) < cluster_size)) {
        return 0;
    }
    return 1;
}

static img_status validate_block_entry_offset(
    uint64_t offset,
    const cluster_geometry* geometry,
    uint64_t file_size,
    uint64_t l1_cluster,
    uint64_t l1_clusters,
    uint64_t refcount_table_cluster,
    uint64_t refcount_table_clusters)
{
    uint64_t cluster;

    if (!host_cluster_offset_valid(offset, geometry, file_size)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    cluster = offset / geometry->cluster_size;
    if ((cluster == 0U) ||
        cluster_in_range(cluster, refcount_table_cluster, refcount_table_clusters) ||
        cluster_in_range(cluster, l1_cluster, l1_clusters)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status validate_image(
    FILE* stream,
    uint64_t file_size,
    const image_header* header,
    const cluster_geometry* geometry,
    uint32_t repair_mode,
    uint64_t** out_table_entries,
    uint64_t* out_table_capacity,
    int* repair_needed_out)
{
    img_status status = IMG_STATUS_OK;
    uint64_t cluster_size;
    uint64_t l1_clusters;
    uint64_t l1_cluster;
    uint64_t refcount_table_cluster;
    uint64_t entries_per_table;
    uint64_t entries_per_block;
    uint64_t table_capacity = 0U;
    uint64_t* table = NULL;
    uint8_t* cluster_buffer = NULL;
    uint8_t* dirty_blocks = NULL;
    uint8_t* chunk = NULL;
    uint64_t repaired_clusters = 0U;
    u64_vector block_indices;
    l2_ref_vector l2_refs;
    l2_ref_vector l2_tables;
    usage_vector usage;
    size_t index;
    size_t position;

    memset(&block_indices, 0, sizeof(block_indices));
    memset(&l2_refs, 0, sizeof(l2_refs));
    memset(&l2_tables, 0, sizeof(l2_tables));
    memset(&usage, 0, sizeof(usage));

    if ((stream == NULL) || (header == NULL) || (geometry == NULL) ||
        (out_table_entries == NULL) || (out_table_capacity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((repair_mode != VALIDATE_REPAIR_STRICT) &&
        (repair_mode != VALIDATE_REPAIR_LEAKS) &&
        (repair_mode != VALIDATE_REPAIR_CHECK_ONLY)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_table_entries = NULL;
    *out_table_capacity = 0U;
    if (repair_needed_out != NULL) {
        *repair_needed_out = 0;
    }

    cluster_size = geometry->cluster_size;
    entries_per_table = geometry->refcount_table_entries;
    entries_per_block = geometry->refcount_block_entries;
    if (!geometry_l1_clusters(geometry, header->l1_size, &l1_clusters)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    l1_cluster = header->l1_table_offset / cluster_size;
    refcount_table_cluster = header->refcount_table_offset / cluster_size;

    if ((refcount_table_cluster == 0U) ||
        ranges_overlap(
            refcount_table_cluster,
            header->refcount_table_clusters,
            l1_cluster,
            l1_clusters)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!checked_mul_u64(
            header->refcount_table_clusters,
            entries_per_table,
            &table_capacity) ||
        (table_capacity == 0U) ||
        (table_capacity > (SIZE_MAX / sizeof(uint64_t)))) {
        return IMG_STATUS_NO_MEMORY;
    }
    table = (uint64_t*)calloc((size_t)table_capacity, sizeof(uint64_t));
    if (table == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    cluster_buffer = (uint8_t*)malloc((size_t)cluster_size);
    if (cluster_buffer == NULL) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    if (repair_mode != VALIDATE_REPAIR_STRICT) {
        if (table_capacity > (uint64_t)SIZE_MAX) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        dirty_blocks = (uint8_t*)calloc((size_t)table_capacity, sizeof(uint8_t));
        if (dirty_blocks == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
    }

    /* Decode the refcount table and validate refcount block references. */
    for (index = 0U; index < (size_t)header->refcount_table_clusters; ++index) {
        uint64_t table_offset = header->refcount_table_offset + ((uint64_t)index * cluster_size);
        size_t entry_index;

        status = io_read(stream, table_offset, cluster_buffer, (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        for (entry_index = 0U; entry_index < (size_t)entries_per_table; ++entry_index) {
            uint64_t raw = read_be64(cluster_buffer + (entry_index * 8U));
            uint64_t block_offset = 0U;
            uint64_t block_cluster;
            uint64_t table_index = ((uint64_t)index * entries_per_table) + entry_index;

            status = refcount_table_entry_decode(raw, &block_offset);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (block_offset == 0U) {
                continue;
            }
            status = validate_block_entry_offset(
                block_offset,
                geometry,
                file_size,
                l1_cluster,
                l1_clusters,
                refcount_table_cluster,
                header->refcount_table_clusters);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            block_cluster = block_offset / cluster_size;
            status = u64_push(&block_indices, block_cluster);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            table[table_index] = block_offset;
        }
    }
    if (block_indices.count > 1U) {
        qsort(block_indices.items, block_indices.count, sizeof(uint64_t), compare_u64);
        for (index = 1U; index < block_indices.count; ++index) {
            if (block_indices.items[index] == block_indices.items[index - 1U]) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
        }
    }

    /* Decode active L1 entries and collect referenced L2 table offsets. */
    {
        const uint64_t chunk_entries = 8192U;

        chunk = (uint8_t*)malloc((size_t)(chunk_entries * 8U));
        if (chunk == NULL) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        position = 0U;
        while (position < (size_t)header->l1_size) {
            uint64_t remaining = (uint64_t)header->l1_size - (uint64_t)position;
            size_t batch = (remaining < chunk_entries) ? (size_t)remaining : (size_t)chunk_entries;
            size_t entry_index;

            status = io_read(
                stream,
                header->l1_table_offset + ((uint64_t)position * 8U),
                chunk,
                batch * 8U);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            for (entry_index = 0U; entry_index < batch; ++entry_index) {
                uint64_t raw = read_be64(chunk + (entry_index * 8U));
                uint64_t l2_offset = 0U;
                int has_l2 = 0;
                uint64_t l2_cluster;

                status = l1_decode(raw, &has_l2, &l2_offset, NULL);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
                if (has_l2 == 0) {
                    continue;
                }
                if (!host_cluster_offset_valid(l2_offset, geometry, file_size)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                l2_cluster = l2_offset / cluster_size;
                if ((l2_cluster == 0U) ||
                    cluster_in_range(l2_cluster, refcount_table_cluster, header->refcount_table_clusters) ||
                    cluster_in_range(l2_cluster, l1_cluster, l1_clusters) ||
                    u64_contains(block_indices.items, block_indices.count, l2_cluster)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                status = l2_ref_push(&l2_refs, l2_offset);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
            position += batch;
        }
    }

    /* Sort and merge L2 references into distinct L2 tables. */
    if (l2_refs.count > 1U) {
        qsort(l2_refs.items, l2_refs.count, sizeof(l2_ref), compare_l2_ref);
    }
    for (index = 0U; index < l2_refs.count; ++index) {
        if ((l2_tables.count > 0U) &&
            (l2_tables.items[l2_tables.count - 1U].offset == l2_refs.items[index].offset)) {
            if (!checked_add_u64(
                    l2_tables.items[l2_tables.count - 1U].refs,
                    l2_refs.items[index].refs,
                    &l2_tables.items[l2_tables.count - 1U].refs)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
        } else {
            status = l2_ref_push(&l2_tables, l2_refs.items[index].offset);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            l2_tables.items[l2_tables.count - 1U].refs = l2_refs.items[index].refs;
        }
    }

    /* Fixed metadata clusters all have expected refcount 1. */
    status = usage_push(&usage, 0U, 1U);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    for (index = 0U; index < (size_t)header->refcount_table_clusters; ++index) {
        status = usage_push(&usage, refcount_table_cluster + index, 1U);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }
    for (index = 0U; index < block_indices.count; ++index) {
        status = usage_push(&usage, block_indices.items[index], 1U);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }
    for (index = 0U; index < (size_t)l1_clusters; ++index) {
        status = usage_push(&usage, l1_cluster + index, 1U);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }
    for (index = 0U; index < l2_tables.count; ++index) {
        status = usage_push(
            &usage,
            l2_tables.items[index].offset / cluster_size,
            l2_tables.items[index].refs);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    /* Scan every distinct active L2 table and collect data references. */
    for (index = 0U; index < l2_tables.count; ++index) {
        uint64_t l2_offset = l2_tables.items[index].offset;
        size_t entry_index;

        status = io_read(stream, l2_offset, cluster_buffer, (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        for (entry_index = 0U; entry_index < (size_t)geometry->l2_entries; ++entry_index) {
            uint64_t raw = read_be64(cluster_buffer + (entry_index * 8U));
            l2_entry descriptor;

            status = l2_decode_supported(raw, &descriptor);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            if (!l2_entry_owns_cluster(&descriptor)) {
                /* Unallocated and zero-plain descriptors own no host cluster. */
                continue;
            }
            /* Normal and zero-allocated descriptors both own one host
             * cluster and must satisfy the same offset/overlap rules. */
            if (!host_cluster_offset_valid(descriptor.host_offset, geometry, file_size)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            {
                uint64_t data_cluster = descriptor.host_offset / cluster_size;

                if ((data_cluster == 0U) ||
                    cluster_in_range(data_cluster, refcount_table_cluster, header->refcount_table_clusters) ||
                    cluster_in_range(data_cluster, l1_cluster, l1_clusters) ||
                    u64_contains(block_indices.items, block_indices.count, data_cluster) ||
                    l2_offset_contains(l2_tables.items, l2_tables.count, descriptor.host_offset)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                status = usage_push(&usage, data_cluster, 1U);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
        }
    }

    /* Merge expected refcounts per host cluster. */
    if (usage.count > 1U) {
        qsort(usage.items, usage.count, sizeof(usage_entry), compare_usage);
    }
    if (usage.count > 0U) {
        size_t write_index = 0U;

        for (index = 1U; index < usage.count; ++index) {
            if (usage.items[index].cluster == usage.items[write_index].cluster) {
                if (!checked_add_u64(
                        usage.items[write_index].count,
                        usage.items[index].count,
                        &usage.items[write_index].count) ||
                    (usage.items[write_index].count > 0xffffU)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
            } else {
                write_index += 1U;
                usage.items[write_index] = usage.items[index];
            }
        }
        usage.count = write_index + 1U;
        for (index = 0U; index < usage.count; ++index) {
            if (usage.items[index].count > 0xffffU) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
        }
    }

    /* Validate every referenced cluster against its actual refcount. */
    {
        uint64_t cached_block_index = UINT64_MAX;

        for (index = 0U; index < usage.count; ++index) {
            uint64_t cluster = usage.items[index].cluster;
            uint64_t block_index;
            uint64_t entry_index;
            uint16_t actual;

            refcount_location(geometry, cluster, &block_index, &entry_index);

            if (block_index >= table_capacity) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            if (table[block_index] == 0U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            if (cached_block_index != block_index) {
                status = io_read(
                    stream,
                    table[block_index],
                    cluster_buffer,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
                cached_block_index = block_index;
            }
            actual = refcount_block_get(cluster_buffer, entry_index);
            if ((uint64_t)actual != usage.items[index].count) {
                if ((repair_mode == VALIDATE_REPAIR_STRICT) ||
                    ((uint64_t)actual < usage.items[index].count)) {
                    /* Under-counts (missing references) are corruption, not
                     * leaks; only over-counts may be lowered safely.  The
                     * over-count is recorded by the full refcount scan
                     * below so every repaired cluster is counted once. */
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
            }
        }
    }

    /* Scan all allocated refcount blocks for leaks or unused over-counts. */
    for (index = 0U; index < (size_t)table_capacity; ++index) {
        uint64_t block_index = (uint64_t)index;
        uint64_t entry_index;

        if (table[index] == 0U) {
            continue;
        }
        status = io_read(
            stream,
            table[index],
            cluster_buffer,
            (size_t)cluster_size);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        for (entry_index = 0U; entry_index < entries_per_block; ++entry_index) {
            uint16_t actual = refcount_block_get(cluster_buffer, entry_index);
            uint64_t cluster_index;
            uint64_t expected = 0U;
            int found;

            if (actual == 0U) {
                continue;
            }
            if (!refcount_cluster_index(
                    geometry,
                    block_index,
                    entry_index,
                    &cluster_index)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            found = usage_find(usage.items, usage.count, cluster_index, &expected);
            if ((found == 0) || (expected != (uint64_t)actual)) {
                if ((repair_mode == VALIDATE_REPAIR_STRICT) ||
                    (expected > (uint64_t)actual)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                dirty_blocks[index] = 1U;
                repaired_clusters += 1U;
            }
        }
    }

    /* All structural checks passed.  Apply the bounded leak repair only
     * after the entire image has been validated, so a structural error can
     * never leave partially modified refcount blocks behind. */
    if (repaired_clusters != 0U) {
        if (repair_needed_out != NULL) {
            *repair_needed_out = 1;
        }
        if (repair_mode == VALIDATE_REPAIR_CHECK_ONLY) {
            status = IMG_STATUS_UNSUPPORTED;
            goto cleanup;
        }
        for (index = 0U; index < (size_t)table_capacity; ++index) {
            uint64_t entry_index;
            int changed = 0;

            if ((dirty_blocks[index] == 0U) || (table[index] == 0U)) {
                continue;
            }
            status = io_read(
                stream,
                table[index],
                cluster_buffer,
                (size_t)cluster_size);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            for (entry_index = 0U; entry_index < entries_per_block; ++entry_index) {
                uint16_t actual = refcount_block_get(cluster_buffer, entry_index);
                uint64_t cluster_index;
                uint64_t expected = 0U;

                if (actual == 0U) {
                    continue;
                }
                if (!refcount_cluster_index(
                        geometry,
                        (uint64_t)index,
                        entry_index,
                        &cluster_index)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                (void)usage_find(usage.items, usage.count, cluster_index, &expected);
                if (expected > (uint64_t)actual) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                if (expected != (uint64_t)actual) {
                    refcount_block_set(cluster_buffer, entry_index, (uint16_t)expected);
                    changed = 1;
                }
            }
            if (changed != 0) {
                status = io_write(
                    stream,
                    table[index],
                    cluster_buffer,
                    (size_t)cluster_size);
                if (status != IMG_STATUS_OK) {
                    goto cleanup;
                }
            }
        }
        status = io_sync(stream);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    *out_table_entries = table;
    *out_table_capacity = table_capacity;
    table = NULL;

cleanup:
    free(table);
    free(cluster_buffer);
    free(dirty_blocks);
    free(chunk);
    free(block_indices.items);
    free(l2_refs.items);
    free(l2_tables.items);
    free(usage.items);
    return status;
}
