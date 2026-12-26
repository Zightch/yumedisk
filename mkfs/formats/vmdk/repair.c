#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct vmdk_gt_ref {
    uint64_t offset;
    uint64_t index;
} vmdk_gt_ref;

typedef struct vmdk_gte_values {
    uint32_t* items;
    size_t count;
    size_t capacity;
} vmdk_gte_values;

static int vmdk_gt_ref_compare(const void* left, const void* right)
{
    const vmdk_gt_ref* a = (const vmdk_gt_ref*)left;
    const vmdk_gt_ref* b = (const vmdk_gt_ref*)right;

    if (a->offset < b->offset) {
        return -1;
    }
    if (a->offset > b->offset) {
        return 1;
    }
    return 0;
}

static int vmdk_gte_compare(const void* left, const void* right)
{
    uint32_t a = *(const uint32_t*)left;
    uint32_t b = *(const uint32_t*)right;

    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

static img_status vmdk_gte_values_append(vmdk_gte_values* values, uint32_t gte)
{
    uint32_t* resized;
    size_t new_capacity;

    if (values->count == values->capacity) {
        new_capacity = (values->capacity == 0U) ? 64U : (values->capacity * 2U);
        if ((new_capacity < values->capacity) ||
            (new_capacity > (SIZE_MAX / sizeof(uint32_t)))) {
            return IMG_STATUS_NO_MEMORY;
        }
        resized = (uint32_t*)realloc(
            values->items,
            new_capacity * sizeof(uint32_t));
        if (resized == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        values->items = resized;
        values->capacity = new_capacity;
    }
    values->items[values->count] = gte;
    values->count += 1U;
    return IMG_STATUS_OK;
}

static int vmdk_repair_ranges_overlap(
    uint64_t start_a,
    uint64_t end_a,
    uint64_t start_b,
    uint64_t end_b)
{
    return (start_a < end_b) && (start_b < end_a);
}

static void vmdk_repair_build_refs(
    const uint32_t* entries,
    uint64_t gt_count,
    vmdk_gt_ref* refs)
{
    uint64_t index;

    for (index = 0U; index < gt_count; ++index) {
        refs[index].offset = (uint64_t)entries[index];
        refs[index].index = index;
    }
    qsort(refs, (size_t)gt_count, sizeof(vmdk_gt_ref), vmdk_gt_ref_compare);
}

static int vmdk_repair_refs_self_overlap(
    const vmdk_gt_ref* refs,
    uint64_t gt_count,
    uint64_t gt_sectors)
{
    uint64_t index;

    for (index = 1U; index < gt_count; ++index) {
        if (refs[index].offset < (refs[index - 1U].offset + gt_sectors)) {
            return 1;
        }
    }
    return 0;
}

static int vmdk_repair_refs_cross_overlap(
    const vmdk_gt_ref* primary_refs,
    const vmdk_gt_ref* redundant_refs,
    uint64_t gt_count,
    uint64_t gt_sectors)
{
    uint64_t left = 0U;
    uint64_t right = 0U;

    while ((left < gt_count) && (right < gt_count)) {
        uint64_t primary_start = primary_refs[left].offset;
        uint64_t primary_end = primary_start + gt_sectors;
        uint64_t redundant_start = redundant_refs[right].offset;
        uint64_t redundant_end = redundant_start + gt_sectors;

        if (primary_end <= redundant_start) {
            left += 1U;
            continue;
        }
        if (redundant_end <= primary_start) {
            right += 1U;
            continue;
        }
        return 1;
    }
    return 0;
}

/* Validates the GT pointer entries of one GD copy against the header geometry
 * and checks that the referenced GT regions do not overlap each other. */
static int vmdk_repair_gd_entries_valid(
    const uint32_t* entries,
    const vmdk_gt_ref* refs,
    uint64_t gt_count,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const vmdk_sparse_geometry* geometry,
    uint64_t host_sectors)
{
    uint64_t index;
    uint64_t gt_sectors = layout->gt_sectors;

    if (gt_count == 0U) {
        return 0;
    }
    for (index = 0U; index < gt_count; ++index) {
        uint64_t entry = (uint64_t)entries[index];
        uint64_t entry_end;

        if ((entry < 1U) ||
            (entry > header->grain_offset_sectors) ||
            (gt_sectors > (header->grain_offset_sectors - entry))) {
            return 0;
        }
        entry_end = entry + gt_sectors;
        if (vmdk_repair_ranges_overlap(
                entry,
                entry_end,
                geometry->descriptor_start,
                geometry->descriptor_end) ||
            vmdk_repair_ranges_overlap(
                entry,
                entry_end,
                geometry->gd_offset,
                geometry->gd_end) ||
            ((geometry->has_redundant != 0) &&
             vmdk_repair_ranges_overlap(
                 entry,
                 entry_end,
                 geometry->rgd_offset,
                 geometry->rgd_end))) {
            return 0;
        }
        if (entry_end > host_sectors) {
            return 0;
        }
    }
    if (vmdk_repair_refs_self_overlap(refs, gt_count, gt_sectors) != 0) {
        return 0;
    }
    return 1;
}

/* Fully validates every GTE of one side's GT set.  Sets valid_out to 0 for any
 * content error and returns an I/O error only for host read/alloc failures. */
static img_status vmdk_repair_validate_gt_set(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const uint32_t* entries,
    uint64_t host_sectors,
    int* valid_out,
    uint64_t* allocated_out)
{
    uint64_t gt_bytes = layout->gt_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    uint64_t gt_count = layout->gt_count;
    uint64_t num_gtes = (uint64_t)header->num_gtes_per_gt;
    int zeroed_grain = vmdk_sparse_zeroed_grain_enabled(header);
    unsigned char* gt_raw = NULL;
    vmdk_gte_values allocated;
    uint64_t gt_index;
    int invalid = 0;
    img_status status = IMG_STATUS_OK;

    *valid_out = 0;
    *allocated_out = 0U;
    if ((gt_count == 0U) || (num_gtes == 0U) ||
        (gt_bytes < (num_gtes * 4U)) ||
        (gt_bytes > (uint64_t)SIZE_MAX) ||
        (gt_count > (UINT64_MAX / num_gtes))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gt_raw = (unsigned char*)malloc((size_t)gt_bytes);
    if (gt_raw == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    memset(&allocated, 0, sizeof(allocated));

    for (gt_index = 0U; gt_index < gt_count; ++gt_index) {
        uint64_t entry_index;
        uint64_t grain_base = gt_index * num_gtes;

        status = vmdk_host_read_at(
            host,
            (uint64_t)entries[gt_index] * (uint64_t)VMDK_SECTOR_SIZE,
            gt_raw,
            (size_t)gt_bytes);
        if (status != IMG_STATUS_OK) {
            break;
        }
        for (entry_index = 0U; entry_index < num_gtes; ++entry_index) {
            uint64_t grain_index = grain_base + entry_index;
            uint32_t gte = vmdk_read_le32(gt_raw + (size_t)(entry_index * 4U));

            if (grain_index >= layout->grain_count) {
                if (gte != 0U) {
                    invalid = 1;
                    break;
                }
                continue;
            }
            if (gte == 0U) {
                continue;
            }
            if (gte == 1U) {
                if (zeroed_grain == 0) {
                    invalid = 1;
                    break;
                }
                continue;
            }
            if (((uint64_t)gte < header->grain_offset_sectors) ||
                (((uint64_t)gte % header->grain_size_sectors) != 0U) ||
                ((uint64_t)gte > host_sectors) ||
                (header->grain_size_sectors > (host_sectors - (uint64_t)gte))) {
                invalid = 1;
                break;
            }
            status = vmdk_gte_values_append(&allocated, gte);
            if (status != IMG_STATUS_OK) {
                break;
            }
        }
        if ((status != IMG_STATUS_OK) || (invalid != 0)) {
            break;
        }
    }
    free(gt_raw);
    if (status == IMG_STATUS_OK) {
        uint64_t index;

        if (invalid != 0) {
            free(allocated.items);
            return IMG_STATUS_OK;
        }
        if (allocated.count > 1U) {
            qsort(
                allocated.items,
                allocated.count,
                sizeof(uint32_t),
                vmdk_gte_compare);
            for (index = 1U; index < (uint64_t)allocated.count; ++index) {
                if (allocated.items[index] == allocated.items[index - 1U]) {
                    free(allocated.items);
                    return IMG_STATUS_OK;
                }
            }
        }
    }
    if (status != IMG_STATUS_OK) {
        free(allocated.items);
        return status;
    }
    *valid_out = 1;
    *allocated_out = (uint64_t)allocated.count;
    free(allocated.items);
    return IMG_STATUS_OK;
}

static img_status vmdk_repair_compare_gt_sets(
    const vmdk_host* host,
    const vmdk_sparse_layout* layout,
    const uint32_t* primary_entries,
    const uint32_t* redundant_entries,
    int* equal_out)
{
    uint64_t gt_bytes = layout->gt_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    unsigned char* primary_raw;
    unsigned char* redundant_raw;
    uint64_t index;
    img_status status = IMG_STATUS_OK;

    *equal_out = 1;
    if ((gt_bytes == 0U) || (gt_bytes > (uint64_t)SIZE_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    primary_raw = (unsigned char*)malloc((size_t)gt_bytes);
    redundant_raw = (unsigned char*)malloc((size_t)gt_bytes);
    if ((primary_raw == NULL) || (redundant_raw == NULL)) {
        free(primary_raw);
        free(redundant_raw);
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < layout->gt_count; ++index) {
        if (primary_entries[index] == redundant_entries[index]) {
            continue;
        }
        status = vmdk_host_read_at(
            host,
            (uint64_t)primary_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
            primary_raw,
            (size_t)gt_bytes);
        if (status == IMG_STATUS_OK) {
            status = vmdk_host_read_at(
                host,
                (uint64_t)redundant_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
                redundant_raw,
                (size_t)gt_bytes);
        }
        if (status != IMG_STATUS_OK) {
            break;
        }
        if (memcmp(primary_raw, redundant_raw, (size_t)gt_bytes) != 0) {
            *equal_out = 0;
            break;
        }
    }
    free(primary_raw);
    free(redundant_raw);
    return status;
}

static img_status vmdk_repair_copy_gt_sets(
    vmdk_host* host,
    const vmdk_sparse_layout* layout,
    const uint32_t* source_entries,
    const uint32_t* target_entries,
    uint32_t* repaired_copies)
{
    uint64_t gt_bytes = layout->gt_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    unsigned char* source_raw;
    unsigned char* target_raw;
    uint64_t index;
    img_status status = IMG_STATUS_OK;

    if ((gt_bytes == 0U) || (gt_bytes > (uint64_t)SIZE_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    source_raw = (unsigned char*)malloc((size_t)gt_bytes);
    target_raw = (unsigned char*)malloc((size_t)gt_bytes);
    if ((source_raw == NULL) || (target_raw == NULL)) {
        free(source_raw);
        free(target_raw);
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < layout->gt_count; ++index) {
        if (source_entries[index] == target_entries[index]) {
            continue;
        }
        status = vmdk_host_read_at(
            host,
            (uint64_t)source_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
            source_raw,
            (size_t)gt_bytes);
        if (status == IMG_STATUS_OK) {
            status = vmdk_host_read_at(
                host,
                (uint64_t)target_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
                target_raw,
                (size_t)gt_bytes);
        }
        if (status != IMG_STATUS_OK) {
            break;
        }
        if (memcmp(source_raw, target_raw, (size_t)gt_bytes) == 0) {
            continue;
        }
        status = vmdk_host_write_at(
            host,
            (uint64_t)target_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
            source_raw,
            (size_t)gt_bytes);
        if (status != IMG_STATUS_OK) {
            break;
        }
        *repaired_copies += 1U;
    }
    free(source_raw);
    free(target_raw);
    return status;
}

static img_status vmdk_repair_needed_status(
    const vmdk_host* host,
    uint32_t metadata_mode)
{
    if (metadata_mode == VMDK_METADATA_MODE_SAFE_REPAIR) {
        if (host->read_only != 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return IMG_STATUS_OK;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}

img_status vmdk_sparse_check_repair_metadata(
    vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    int has_embedded_descriptor,
    uint32_t metadata_mode,
    vmdk_repair_result* result)
{
    vmdk_sparse_geometry geometry;
    unsigned char* primary_raw = NULL;
    unsigned char* redundant_raw = NULL;
    uint32_t* primary_entries = NULL;
    uint32_t* redundant_entries = NULL;
    vmdk_gt_ref* primary_refs = NULL;
    vmdk_gt_ref* redundant_refs = NULL;
    uint64_t gt_count;
    uint64_t host_sectors;
    size_t gd_bytes;
    int has_redundant;
    int primary_struct_valid = 0;
    int redundant_struct_valid = 0;
    int primary_content_valid = 0;
    int redundant_content_valid = 0;
    int gt_equal = 0;
    uint64_t primary_allocated = 0U;
    uint64_t redundant_allocated = 0U;
    uint64_t index;
    const uint32_t* source_gt_entries = NULL;
    const uint32_t* target_gt_entries = NULL;
    img_status status;

    if ((host == NULL) || (header == NULL) || (layout == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((metadata_mode != VMDK_METADATA_MODE_CHECK) &&
        (metadata_mode != VMDK_METADATA_MODE_SAFE_REPAIR)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((host->size_bytes < (uint64_t)VMDK_HEADER_SIZE) ||
        ((host->size_bytes % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    host_sectors = host->size_bytes / (uint64_t)VMDK_SECTOR_SIZE;
    status = vmdk_sparse_resolve_geometry(
        header,
        layout,
        host_sectors,
        has_embedded_descriptor,
        &geometry);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    gt_count = layout->gt_count;
    if ((gt_count == 0U) ||
        (gt_count > (uint64_t)(SIZE_MAX / sizeof(uint32_t))) ||
        (gt_count > (uint64_t)(SIZE_MAX / sizeof(vmdk_gt_ref)))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    gd_bytes = (size_t)gt_count * sizeof(uint32_t);
    has_redundant = geometry.has_redundant;

    primary_raw = (unsigned char*)malloc(gd_bytes);
    primary_entries = (uint32_t*)malloc(gd_bytes);
    primary_refs = (vmdk_gt_ref*)malloc(
        (size_t)gt_count * sizeof(vmdk_gt_ref));
    if ((primary_raw == NULL) || (primary_entries == NULL) ||
        (primary_refs == NULL)) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    status = vmdk_host_read_at(
        host,
        geometry.gd_offset * (uint64_t)VMDK_SECTOR_SIZE,
        primary_raw,
        gd_bytes);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    for (index = 0U; index < gt_count; ++index) {
        primary_entries[index] =
            vmdk_read_le32(primary_raw + (size_t)(index * 4U));
    }
    vmdk_repair_build_refs(primary_entries, gt_count, primary_refs);
    primary_struct_valid = vmdk_repair_gd_entries_valid(
        primary_entries,
        primary_refs,
        gt_count,
        header,
        layout,
        &geometry,
        host_sectors);

    if (has_redundant != 0) {
        redundant_raw = (unsigned char*)malloc(gd_bytes);
        redundant_entries = (uint32_t*)malloc(gd_bytes);
        redundant_refs = (vmdk_gt_ref*)malloc(
            (size_t)gt_count * sizeof(vmdk_gt_ref));
        if ((redundant_raw == NULL) || (redundant_entries == NULL) ||
            (redundant_refs == NULL)) {
            status = IMG_STATUS_NO_MEMORY;
            goto cleanup;
        }
        status = vmdk_host_read_at(
            host,
            geometry.rgd_offset * (uint64_t)VMDK_SECTOR_SIZE,
            redundant_raw,
            gd_bytes);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        for (index = 0U; index < gt_count; ++index) {
            redundant_entries[index] =
                vmdk_read_le32(redundant_raw + (size_t)(index * 4U));
        }
        vmdk_repair_build_refs(
            redundant_entries,
            gt_count,
            redundant_refs);
        redundant_struct_valid = vmdk_repair_gd_entries_valid(
            redundant_entries,
            redundant_refs,
            gt_count,
            header,
            layout,
            &geometry,
            host_sectors);
    }

    if (has_redundant == 0) {
        if (primary_struct_valid == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        status = vmdk_repair_validate_gt_set(
            host,
            header,
            layout,
            primary_entries,
            host_sectors,
            &primary_content_valid,
            &primary_allocated);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (primary_content_valid == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        if (result != NULL) {
            result->allocated_grains += primary_allocated;
        }
        status = IMG_STATUS_OK;
        goto cleanup;
    }

    if ((primary_struct_valid == 0) && (redundant_struct_valid == 0)) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto cleanup;
    }

    /* One directory copy has invalid pointers: copy the valid directory over
     * the damaged one after proving the valid side's GT contents are intact. */
    if (primary_struct_valid != redundant_struct_valid) {
        const uint32_t* source_entries;
        const unsigned char* source_raw;
        uint64_t target_directory_offset;
        uint64_t source_allocated = 0U;
        int source_valid = 0;

        if (primary_struct_valid != 0) {
            source_entries = primary_entries;
            source_raw = primary_raw;
            target_directory_offset = geometry.rgd_offset;
        } else {
            source_entries = redundant_entries;
            source_raw = redundant_raw;
            target_directory_offset = geometry.gd_offset;
        }
        status = vmdk_repair_validate_gt_set(
            host,
            header,
            layout,
            source_entries,
            host_sectors,
            &source_valid,
            &source_allocated);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (source_valid == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        status = vmdk_repair_needed_status(host, metadata_mode);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        status = vmdk_host_write_at(
            host,
            target_directory_offset * (uint64_t)VMDK_SECTOR_SIZE,
            source_raw,
            gd_bytes);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        status = vmdk_host_flush(host);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (result != NULL) {
            result->repaired_gd_copies += 1U;
            result->allocated_grains += source_allocated;
        }
        status = IMG_STATUS_OK;
        goto cleanup;
    }

    /* Both directory copies are structurally valid.  If they are distinct,
     * the GT regions they point to must not overlap.  Identical directories
     * (for example after an earlier directory repair) share the same GTs. */
    if (memcmp(primary_entries, redundant_entries, gd_bytes) != 0) {
        if (vmdk_repair_refs_cross_overlap(
                primary_refs,
                redundant_refs,
                gt_count,
                layout->gt_sectors) != 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
    }

    status = vmdk_repair_validate_gt_set(
        host,
        header,
        layout,
        primary_entries,
        host_sectors,
        &primary_content_valid,
        &primary_allocated);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    status = vmdk_repair_validate_gt_set(
        host,
        header,
        layout,
        redundant_entries,
        host_sectors,
        &redundant_content_valid,
        &redundant_allocated);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }

    if ((primary_content_valid != 0) && (redundant_content_valid != 0)) {
        status = vmdk_repair_compare_gt_sets(
            host,
            layout,
            primary_entries,
            redundant_entries,
            &gt_equal);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (gt_equal == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        if (result != NULL) {
            result->allocated_grains += primary_allocated;
        }
        status = IMG_STATUS_OK;
        goto cleanup;
    }
    if ((primary_content_valid == 0) && (redundant_content_valid == 0)) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto cleanup;
    }

    /* Exactly one GT set is fully valid; restore all differing damaged GT
     * copies from it. */
    if (primary_content_valid != 0) {
        source_gt_entries = primary_entries;
        target_gt_entries = redundant_entries;
    } else {
        source_gt_entries = redundant_entries;
        target_gt_entries = primary_entries;
    }
    status = vmdk_repair_needed_status(host, metadata_mode);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    {
        uint32_t repaired_copies = 0U;

        status = vmdk_repair_copy_gt_sets(
            host,
            layout,
            source_gt_entries,
            target_gt_entries,
            &repaired_copies);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        status = vmdk_host_flush(host);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (result != NULL) {
            result->repaired_gt_copies += repaired_copies;
            result->allocated_grains += (primary_content_valid != 0)
                ? primary_allocated
                : redundant_allocated;
        }
    }
    status = IMG_STATUS_OK;

cleanup:
    free(primary_raw);
    free(redundant_raw);
    free(primary_entries);
    free(redundant_entries);
    free(primary_refs);
    free(redundant_refs);
    return status;
}

img_status vmdk_file_check_and_repair(
    img_io* io,
    uint32_t flags,
    vmdk_repair_result* result)
{
    vmdk_disk* disk;
    vmdk_repair_result local_result;
    uint32_t metadata_mode;
    uint32_t index;
    img_status status;

    if ((flags & ~VMDK_REPAIR_SAFE) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vmdk_get_disk(io, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    memset(&local_result, 0, sizeof(local_result));
    metadata_mode = ((flags & VMDK_REPAIR_SAFE) != 0U)
        ? VMDK_METADATA_MODE_SAFE_REPAIR
        : VMDK_METADATA_MODE_CHECK;

    for (index = 0U; index < disk->extent_count; ++index) {
        vmdk_extent* extent = &disk->extents[index];
        vmdk_repair_result extent_result;

        local_result.checked_extents += 1U;
        if (extent->is_sparse == 0) {
            uint64_t size_bytes;

            if ((extent->size_sectors == 0U) ||
                (extent->size_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE))) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            size_bytes = extent->size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
            if ((extent->flat_offset_bytes > extent->host.size_bytes) ||
                (size_bytes > (extent->host.size_bytes - extent->flat_offset_bytes))) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            continue;
        }
        memset(&extent_result, 0, sizeof(extent_result));
        status = vmdk_sparse_check_repair_metadata(
            &extent->host,
            &extent->sparse.header,
            &extent->sparse.layout,
            (extent->sparse.header.descriptor_offset_sectors != 0U ||
             extent->sparse.header.descriptor_size_sectors != 0U) ? 1 : 0,
            metadata_mode,
            &extent_result);
        if (status != IMG_STATUS_OK) {
            break;
        }
        local_result.repaired_gd_copies += extent_result.repaired_gd_copies;
        local_result.repaired_gt_copies += extent_result.repaired_gt_copies;
        if ((extent_result.repaired_gd_copies != 0U) ||
            (extent_result.repaired_gt_copies != 0U)) {
            uint64_t host_sectors =
                extent->host.size_bytes / (uint64_t)VMDK_SECTOR_SIZE;

            vmdk_sparse_extent_release(&extent->sparse);
            status = vmdk_sparse_load_metadata(
                &extent->host,
                &extent->sparse,
                host_sectors,
                (extent->sparse.header.descriptor_offset_sectors != 0U ||
                 extent->sparse.header.descriptor_size_sectors != 0U) ? 1 : 0);
            if (status != IMG_STATUS_OK) {
                break;
            }
        }
        local_result.allocated_grains += extent->sparse.allocated_grains;
    }
    if (status == IMG_STATUS_OK) {
        if (result != NULL) {
            *result = local_result;
        }
    }
    return status;
}
