#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct vmdk_gt_ref {
    uint64_t offset;
    uint64_t index;
} vmdk_gt_ref;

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

    if (gt_count == 0U) {
        return 0;
    }
    for (index = 0U; index < gt_count; ++index) {
        if (vmdk_sparse_gt_entry_valid(
                header,
                layout,
                geometry,
                host_sectors,
                (uint64_t)entries[index]) == 0) {
            return 0;
        }
    }
    if (vmdk_repair_refs_self_overlap(
            refs,
            gt_count,
            layout->gt_sectors) != 0) {
        return 0;
    }
    return 1;
}

static img_status vmdk_repair_sync_gt_sets(
    vmdk_host* host,
    const vmdk_sparse_layout* layout,
    const uint32_t* source_entries,
    const uint32_t* target_entries,
    int write_changes,
    int* equal_out,
    uint32_t* repaired_copies)
{
    uint64_t gt_bytes = layout->gt_sectors * (uint64_t)VMDK_SECTOR_SIZE;
    unsigned char* source_raw;
    unsigned char* target_raw;
    uint64_t index;
    img_status status = IMG_STATUS_OK;

    if (equal_out != NULL) {
        *equal_out = 1;
    }
    if (repaired_copies != NULL) {
        *repaired_copies = 0U;
    }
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
        if (equal_out != NULL) {
            *equal_out = 0;
        }
        if (write_changes == 0) {
            break;
        }
        status = vmdk_host_write_at(
            host,
            (uint64_t)target_entries[index] * (uint64_t)VMDK_SECTOR_SIZE,
            source_raw,
            (size_t)gt_bytes);
        if (status != IMG_STATUS_OK) {
            break;
        }
        if (repaired_copies != NULL) {
            *repaired_copies += 1U;
        }
    }
    free(source_raw);
    free(target_raw);
    return status;
}

static img_status vmdk_repair_needed_status(
    const vmdk_host* host,
    uint32_t metadata_mode,
    int* repair_needed_out)
{
    if (repair_needed_out != NULL) {
        *repair_needed_out = 1;
    }
    if (metadata_mode == VMDK_METADATA_MODE_SAFE_REPAIR) {
        if (host->read_only != 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
        return IMG_STATUS_OK;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}

static img_status vmdk_repair_load_gd_copy(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const vmdk_sparse_geometry* geometry,
    uint64_t host_sectors,
    uint64_t directory_offset,
    size_t gd_bytes,
    uint32_t** entries_out,
    unsigned char** raw_out,
    vmdk_gt_ref** refs_out,
    int* valid_out)
{
    unsigned char* raw = (unsigned char*)malloc(gd_bytes);
    uint32_t* entries = (uint32_t*)malloc(gd_bytes);
    vmdk_gt_ref* refs = (vmdk_gt_ref*)malloc(
        (size_t)layout->gt_count * sizeof(vmdk_gt_ref));
    uint64_t index;
    img_status status;

    if ((raw == NULL) || (entries == NULL) || (refs == NULL)) {
        free(raw);
        free(entries);
        free(refs);
        return IMG_STATUS_NO_MEMORY;
    }
    status = vmdk_host_read_at(
        host,
        directory_offset * (uint64_t)VMDK_SECTOR_SIZE,
        raw,
        gd_bytes);
    if (status != IMG_STATUS_OK) {
        free(raw);
        free(entries);
        free(refs);
        return status;
    }
    for (index = 0U; index < layout->gt_count; ++index) {
        entries[index] = vmdk_read_le32(raw + (size_t)(index * 4U));
    }
    vmdk_repair_build_refs(entries, layout->gt_count, refs);
    *valid_out = vmdk_repair_gd_entries_valid(
        entries,
        refs,
        layout->gt_count,
        header,
        layout,
        geometry,
        host_sectors);
    *entries_out = entries;
    *raw_out = raw;
    *refs_out = refs;
    return IMG_STATUS_OK;
}

static img_status vmdk_repair_apply_gd_directory(
    vmdk_host* host,
    uint32_t metadata_mode,
    const unsigned char* source_raw,
    uint64_t target_directory_offset,
    size_t gd_bytes,
    uint64_t source_allocated,
    vmdk_repair_result* result,
    int* repair_needed_out)
{
    img_status status = vmdk_repair_needed_status(
        host,
        metadata_mode,
        repair_needed_out);

    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_host_write_at(
        host,
        target_directory_offset * (uint64_t)VMDK_SECTOR_SIZE,
        source_raw,
        gd_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_host_flush(host);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (result != NULL) {
        result->repaired_gd_copies += 1U;
        result->allocated_grains += source_allocated;
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_repair_apply_gt_copies(
    vmdk_host* host,
    const vmdk_sparse_layout* layout,
    uint32_t metadata_mode,
    const uint32_t* source_entries,
    const uint32_t* target_entries,
    uint64_t source_allocated,
    vmdk_repair_result* result,
    int* repair_needed_out)
{
    uint32_t repaired_copies = 0U;
    img_status status = vmdk_repair_needed_status(
        host,
        metadata_mode,
        repair_needed_out);

    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_repair_sync_gt_sets(
        host,
        layout,
        source_entries,
        target_entries,
        1,
        NULL,
        &repaired_copies);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_host_flush(host);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (result != NULL) {
        result->repaired_gt_copies += repaired_copies;
        result->allocated_grains += source_allocated;
    }
    return IMG_STATUS_OK;
}

img_status vmdk_sparse_check_repair_metadata(
    vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    int has_embedded_descriptor,
    uint32_t metadata_mode,
    vmdk_repair_result* result,
    int* repair_needed_out)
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
    img_status status;

    if (repair_needed_out != NULL) {
        *repair_needed_out = 0;
    }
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

    status = vmdk_repair_load_gd_copy(
        host,
        header,
        layout,
        &geometry,
        host_sectors,
        geometry.gd_offset,
        gd_bytes,
        &primary_entries,
        &primary_raw,
        &primary_refs,
        &primary_struct_valid);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    if (has_redundant != 0) {
        status = vmdk_repair_load_gd_copy(
            host,
            header,
            layout,
            &geometry,
            host_sectors,
            geometry.rgd_offset,
            gd_bytes,
            &redundant_entries,
            &redundant_raw,
            &redundant_refs,
            &redundant_struct_valid);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }

    if (has_redundant == 0) {
        if (primary_struct_valid == 0) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        status = vmdk_sparse_validate_gt_set(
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
        status = vmdk_sparse_validate_gt_set(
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
        status = vmdk_repair_apply_gd_directory(
            host,
            metadata_mode,
            source_raw,
            target_directory_offset,
            gd_bytes,
            source_allocated,
            result,
            repair_needed_out);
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

    status = vmdk_sparse_validate_gt_set(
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
    status = vmdk_sparse_validate_gt_set(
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
        status = vmdk_repair_sync_gt_sets(
            host,
            layout,
            primary_entries,
            redundant_entries,
            0,
            &gt_equal,
            NULL);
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
        status = vmdk_repair_apply_gt_copies(
            host,
            layout,
            metadata_mode,
            primary_entries,
            redundant_entries,
            primary_allocated,
            result,
            repair_needed_out);
    } else {
        status = vmdk_repair_apply_gt_copies(
            host,
            layout,
            metadata_mode,
            redundant_entries,
            primary_entries,
            redundant_allocated,
            result,
            repair_needed_out);
    }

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
    img_instance* io,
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
            uint64_t size_bytes = 0U;

            if ((extent->size_sectors == 0U) ||
                (vmdk_sectors_to_bytes(
                     extent->size_sectors,
                     &size_bytes) == 0) ||
                (extent->flat_offset_bytes > extent->host.size_bytes) ||
                (size_bytes >
                 (extent->host.size_bytes - extent->flat_offset_bytes))) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            continue;
        }
        {
            int has_embedded_descriptor =
                ((extent->sparse.header.descriptor_offset_sectors != 0U) ||
                 (extent->sparse.header.descriptor_size_sectors != 0U))
                ? 1
                : 0;

            memset(&extent_result, 0, sizeof(extent_result));
            status = vmdk_sparse_check_repair_metadata(
                &extent->host,
                &extent->sparse.header,
                &extent->sparse.layout,
                has_embedded_descriptor,
                metadata_mode,
                &extent_result,
                NULL);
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
                    has_embedded_descriptor);
                if (status != IMG_STATUS_OK) {
                    break;
                }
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
