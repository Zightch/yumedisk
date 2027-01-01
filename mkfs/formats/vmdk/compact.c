#include "internal.h"

#include "../common/file_ops.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VMDK_REBUILD_CHUNK 65536U

static img_status vmdk_rebuild_calculate_metadata(
    const vmdk_sparse_header* base_header,
    uint64_t host_sectors,
    const vmdk_sparse_layout* layout,
    vmdk_sparse_header* new_header,
    uint64_t* out_rgd_offset,
    uint64_t* out_rgt_offset,
    uint64_t* out_gd_offset,
    uint64_t* out_gt_offset,
    uint64_t* out_grain_offset)
{
    uint64_t metadata_start;
    uint64_t gd_sectors = layout->gd_sectors;
    uint64_t gt_count = layout->gt_count;
    uint64_t gt_sectors = layout->gt_sectors;
    uint64_t gt_area;
    uint64_t rgd_offset = 0U;
    uint64_t rgt_offset = 0U;
    uint64_t gd_offset;
    uint64_t gt_offset;
    uint64_t metadata_end;
    uint64_t grain_offset;
    uint64_t grain_sectors = base_header->grain_size_sectors;
    uint64_t descriptor_offset = 0U;
    uint64_t descriptor_size = 0U;
    int has_redundant = ((base_header->flags & VMDK_FLAG_REDUNDANT_GD) != 0U);
    img_status status;

    status = vmdk_sparse_descriptor_range(
        base_header,
        host_sectors,
        &descriptor_offset,
        &descriptor_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    metadata_start = descriptor_offset + descriptor_size;
    if (gt_count > (UINT64_MAX / gt_sectors)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    gt_area = gt_count * gt_sectors;

    if (has_redundant != 0) {
        rgd_offset = metadata_start;
        if (gd_sectors > (UINT64_MAX - rgd_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        rgt_offset = rgd_offset + gd_sectors;
        if (gt_area > (UINT64_MAX - rgt_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        gd_offset = rgt_offset + gt_area;
        if (gd_sectors > (UINT64_MAX - gd_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        gt_offset = gd_offset + gd_sectors;
        if (gt_area > (UINT64_MAX - gt_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        metadata_end = gt_offset + gt_area;
    } else {
        gd_offset = metadata_start;
        if (gd_sectors > (UINT64_MAX - gd_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        gt_offset = gd_offset + gd_sectors;
        if (gt_area > (UINT64_MAX - gt_offset)) {
            return IMG_STATUS_UNSUPPORTED;
        }
        metadata_end = gt_offset + gt_area;
    }
    if ((metadata_end < metadata_start) || (metadata_end > UINT32_MAX)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (metadata_end > (UINT64_MAX - (grain_sectors - 1U))) {
        return IMG_STATUS_UNSUPPORTED;
    }
    grain_offset =
        ((metadata_end + grain_sectors - 1U) / grain_sectors) * grain_sectors;
    if ((grain_offset == 0U) || (grain_offset > UINT32_MAX) ||
        (grain_offset > (UINT64_C(0x100000000) - grain_sectors))) {
        return IMG_STATUS_UNSUPPORTED;
    }

    *new_header = *base_header;
    new_header->gd_offset_sectors = gd_offset;
    new_header->rgd_offset_sectors = (has_redundant != 0) ? rgd_offset : 0U;
    new_header->grain_offset_sectors = grain_offset;
    *out_rgd_offset = rgd_offset;
    *out_rgt_offset = rgt_offset;
    *out_gd_offset = gd_offset;
    *out_gt_offset = gt_offset;
    *out_grain_offset = grain_offset;
    return IMG_STATUS_OK;
}

img_status vmdk_temp_file_create(
    const char* target_path,
    const char* tag,
    char* out_path,
    size_t out_path_capacity,
    FILE** out_stream)
{
    uint32_t attempt;

    if ((target_path == NULL) || (target_path[0] == '\0') ||
        (tag == NULL) || (out_path == NULL) || (out_path_capacity == 0U) ||
        (out_stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *out_stream = NULL;
    for (attempt = 0U; attempt < 8U; ++attempt) {
        uint32_t token = vmdk_generate_cid();
        int written;
        FILE* stream;

        written = snprintf(
            out_path,
            out_path_capacity,
            "%s.%s%08x.tmp",
            target_path,
            tag,
            (unsigned)token);
        if ((written < 0) || ((size_t)written >= out_path_capacity)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        errno = 0;
        stream = mkfs_file_open_utf8(out_path, "w+bx");
        if (stream != NULL) {
            *out_stream = stream;
            return IMG_STATUS_OK;
        }
        if (errno != EEXIST) {
            return IMG_STATUS_IO_ERROR;
        }
    }
    return IMG_STATUS_IO_ERROR;
}

static img_status vmdk_rebuild_write_metadata(
    vmdk_host* temp_host,
    const vmdk_host* old_host,
    const vmdk_sparse_header* new_header,
    const vmdk_sparse_layout* new_layout,
    uint64_t new_capacity_sectors,
    int patch_descriptor_size,
    uint64_t gd_offset,
    uint64_t rgd_offset,
    const uint32_t* gd_entries,
    const uint32_t* rgd_entries)
{
    size_t descriptor_bytes =
        (size_t)new_header->descriptor_size_sectors * (size_t)VMDK_SECTOR_SIZE;
    size_t gd_bytes =
        (size_t)new_layout->gd_sectors * (size_t)VMDK_SECTOR_SIZE;
    unsigned char* descriptor_raw = NULL;
    unsigned char* descriptor_out = NULL;
    unsigned char* gd_buf = NULL;
    unsigned char header_raw[VMDK_HEADER_SIZE];
    uint64_t gt_index;
    img_status status;

    descriptor_raw = (unsigned char*)malloc(descriptor_bytes);
    descriptor_out = (unsigned char*)calloc(1U, descriptor_bytes);
    gd_buf = (unsigned char*)calloc(1U, gd_bytes);
    if ((descriptor_raw == NULL) || (descriptor_out == NULL) ||
        (gd_buf == NULL)) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    status = vmdk_host_read_at(
        old_host,
        new_header->descriptor_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE,
        descriptor_raw,
        descriptor_bytes);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    if (patch_descriptor_size != 0) {
        size_t text_length = 0U;
        size_t out_length = 0U;

        while ((text_length < descriptor_bytes) &&
               (descriptor_raw[text_length] != 0U)) {
            text_length += 1U;
        }
        status = vmdk_descriptor_patch_extent_size(
            descriptor_raw,
            text_length,
            new_capacity_sectors,
            descriptor_out,
            descriptor_bytes,
            &out_length);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    } else {
        memcpy(descriptor_out, descriptor_raw, descriptor_bytes);
    }

    status = vmdk_host_resize(
        temp_host,
        new_header->grain_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    vmdk_sparse_encode_header(new_header, header_raw);
    status = vmdk_host_write_at(temp_host, 0U, header_raw, sizeof(header_raw));
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    status = vmdk_host_write_at(
        temp_host,
        new_header->descriptor_offset_sectors * (uint64_t)VMDK_SECTOR_SIZE,
        descriptor_out,
        descriptor_bytes);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    for (gt_index = 0U; gt_index < new_layout->gt_count; ++gt_index) {
        vmdk_write_le32(
            gd_buf + (size_t)(gt_index * 4U),
            gd_entries[gt_index]);
    }
    status = vmdk_host_write_at(
        temp_host,
        gd_offset * (uint64_t)VMDK_SECTOR_SIZE,
        gd_buf,
        gd_bytes);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    if (rgd_entries != NULL) {
        memset(gd_buf, 0, gd_bytes);
        for (gt_index = 0U; gt_index < new_layout->gt_count; ++gt_index) {
            vmdk_write_le32(
                gd_buf + (size_t)(gt_index * 4U),
                rgd_entries[gt_index]);
        }
        status = vmdk_host_write_at(
            temp_host,
            rgd_offset * (uint64_t)VMDK_SECTOR_SIZE,
            gd_buf,
            gd_bytes);
    }

cleanup:
    free(descriptor_raw);
    free(descriptor_out);
    free(gd_buf);
    return status;
}

static img_status vmdk_rebuild_grain_all_zero(
    const vmdk_host* host,
    uint64_t grain_sector,
    uint64_t scan_bytes,
    int* all_zero_out)
{
    unsigned char chunk[VMDK_REBUILD_CHUNK];
    uint64_t offset;
    img_status status;

    *all_zero_out = 1;
    for (offset = 0U; offset < scan_bytes; offset += VMDK_REBUILD_CHUNK) {
        size_t piece = (scan_bytes - offset > VMDK_REBUILD_CHUNK)
            ? VMDK_REBUILD_CHUNK
            : (size_t)(scan_bytes - offset);

        status = vmdk_host_read_at(
            host,
            (grain_sector * (uint64_t)VMDK_SECTOR_SIZE) + offset,
            chunk,
            piece);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (vmdk_bytes_are_zero(chunk, piece) == 0) {
            *all_zero_out = 0;
            return IMG_STATUS_OK;
        }
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_rebuild_grain_matches_parent(
    const vmdk_disk* disk,
    const vmdk_host* old_host,
    uint64_t old_sector,
    uint64_t grain_offset_bytes,
    uint64_t content_bytes,
    uint64_t visible_bytes,
    int* equal_out)
{
    unsigned char old_chunk[VMDK_REBUILD_CHUNK];
    unsigned char parent_chunk[VMDK_REBUILD_CHUNK];
    uint64_t offset;
    img_status status;

    *equal_out = 1;
    for (offset = 0U; offset < visible_bytes; offset += VMDK_REBUILD_CHUNK) {
        size_t piece = (visible_bytes - offset > VMDK_REBUILD_CHUNK)
            ? VMDK_REBUILD_CHUNK
            : (size_t)(visible_bytes - offset);
        size_t from_old = 0U;

        memset(old_chunk, 0, piece);
        if (offset < content_bytes) {
            from_old = (size_t)(
                (content_bytes - offset < piece)
                ? (content_bytes - offset)
                : piece);
            status = vmdk_host_read_at(
                old_host,
                (old_sector * (uint64_t)VMDK_SECTOR_SIZE) + offset,
                old_chunk,
                from_old);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        status = vmdk_disk_read_internal(
            disk->parent,
            grain_offset_bytes + offset,
            parent_chunk,
            piece);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(old_chunk, parent_chunk, piece) != 0) {
            *equal_out = 0;
            return IMG_STATUS_OK;
        }
    }
    return IMG_STATUS_OK;
}

static img_status vmdk_rebuild_copy_grain(
    const vmdk_host* old_host,
    uint64_t old_sector,
    vmdk_host* temp_host,
    uint64_t target_sector,
    uint64_t content_bytes,
    uint64_t grain_bytes)
{
    unsigned char chunk[VMDK_REBUILD_CHUNK];
    uint64_t offset;
    img_status status;

    for (offset = 0U; offset < content_bytes; offset += VMDK_REBUILD_CHUNK) {
        size_t piece = (content_bytes - offset > VMDK_REBUILD_CHUNK)
            ? VMDK_REBUILD_CHUNK
            : (size_t)(content_bytes - offset);

        status = vmdk_host_read_at(
            old_host,
            (old_sector * (uint64_t)VMDK_SECTOR_SIZE) + offset,
            chunk,
            piece);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vmdk_host_write_at(
            temp_host,
            (target_sector * (uint64_t)VMDK_SECTOR_SIZE) + offset,
            chunk,
            piece);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    if (content_bytes < grain_bytes) {
        return vmdk_host_fill_range(
            temp_host,
            (target_sector * (uint64_t)VMDK_SECTOR_SIZE) + content_bytes,
            grain_bytes - content_bytes,
            0U);
    }
    return IMG_STATUS_OK;
}

typedef struct vmdk_rebuild_plan {
    vmdk_sparse_header header;
    vmdk_sparse_layout layout;
    uint32_t* gd_entries;
    uint32_t* rgd_entries;
    uint64_t rgd_offset;
    uint64_t rgt_offset;
    uint64_t gd_offset;
    uint64_t gt_offset;
    uint64_t grain_offset;
} vmdk_rebuild_plan;

static void vmdk_rebuild_plan_release(vmdk_rebuild_plan* plan)
{
    if (plan == NULL) {
        return;
    }
    free(plan->gd_entries);
    free(plan->rgd_entries);
    memset(plan, 0, sizeof(*plan));
}

static img_status vmdk_rebuild_plan_build(
    const vmdk_sparse_header* old_header,
    uint64_t old_host_sectors,
    uint64_t new_capacity_sectors,
    vmdk_rebuild_plan* plan)
{
    uint32_t grain_sectors;
    uint32_t num_gtes;
    int has_redundant;
    uint64_t gt_index;
    img_status status;

    if ((old_header == NULL) || (plan == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(plan, 0, sizeof(*plan));
    grain_sectors = (uint32_t)old_header->grain_size_sectors;
    num_gtes = old_header->num_gtes_per_gt;
    status = vmdk_sparse_calculate_layout(
        new_capacity_sectors,
        grain_sectors,
        num_gtes,
        &plan->layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vmdk_rebuild_calculate_metadata(
        old_header,
        old_host_sectors,
        &plan->layout,
        &plan->header,
        &plan->rgd_offset,
        &plan->rgt_offset,
        &plan->gd_offset,
        &plan->gt_offset,
        &plan->grain_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    plan->header.capacity_sectors = new_capacity_sectors;
    has_redundant = ((plan->header.flags & VMDK_FLAG_REDUNDANT_GD) != 0U);
    if ((plan->layout.gt_count == 0U) ||
        (plan->layout.gt_count > (uint64_t)(SIZE_MAX / sizeof(uint32_t)))) {
        return IMG_STATUS_NO_MEMORY;
    }
    plan->gd_entries = (uint32_t*)calloc(
        (size_t)plan->layout.gt_count,
        sizeof(uint32_t));
    if (plan->gd_entries == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    if (has_redundant != 0) {
        plan->rgd_entries = (uint32_t*)calloc(
            (size_t)plan->layout.gt_count,
            sizeof(uint32_t));
        if (plan->rgd_entries == NULL) {
            vmdk_rebuild_plan_release(plan);
            return IMG_STATUS_NO_MEMORY;
        }
    }
    for (gt_index = 0U; gt_index < plan->layout.gt_count; ++gt_index) {
        uint64_t primary =
            plan->gt_offset + (gt_index * plan->layout.gt_sectors);
        uint64_t redundant =
            plan->rgt_offset + (gt_index * plan->layout.gt_sectors);

        if ((primary > UINT32_MAX) ||
            ((has_redundant != 0) && (redundant > UINT32_MAX))) {
            vmdk_rebuild_plan_release(plan);
            return IMG_STATUS_UNSUPPORTED;
        }
        plan->gd_entries[gt_index] = (uint32_t)primary;
        if (has_redundant != 0) {
            plan->rgd_entries[gt_index] = (uint32_t)redundant;
        }
    }
    return IMG_STATUS_OK;
}

img_status vmdk_monolithic_rebuild(
    vmdk_disk* disk,
    uint64_t new_capacity_sectors,
    int patch_descriptor_size,
    vmdk_compact_result* result)
{
    vmdk_extent* extent;
    const vmdk_sparse_header* old_header;
    const vmdk_sparse_layout* old_layout;
    vmdk_rebuild_plan plan;
    uint32_t grain_sectors;
    uint32_t num_gtes;
    uint64_t grain_bytes;
    uint64_t old_capacity_sectors;
    uint64_t old_capacity_bytes;
    uint64_t new_capacity_bytes;
    int has_redundant;
    char temp_path[VMDK_PATH_MAX];
    FILE* temp_stream = NULL;
    vmdk_host temp_host;
    int temp_created = 0;
    unsigned char* old_gt_buf = NULL;
    unsigned char* new_gt_buf = NULL;
    size_t old_gt_bytes = 0U;
    size_t new_gt_bytes = 0U;
    uint64_t old_host_size;
    uint64_t old_host_sectors;
    uint64_t old_allocated_grains;
    uint64_t next_sector;
    uint64_t kept_grains = 0U;
    uint64_t gt_index;
    img_status status = IMG_STATUS_OK;

    if (disk == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memset(&temp_host, 0, sizeof(temp_host));
    memset(&plan, 0, sizeof(plan));
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->write_broken != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (vmdk_disk_is_monolithic_sparse(disk) == 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((new_capacity_sectors == 0U) ||
        (vmdk_sectors_to_bytes(
             new_capacity_sectors,
             &new_capacity_bytes) == 0)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((patch_descriptor_size != 0) && (disk->parent != NULL)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    extent = &disk->extents[0];
    old_header = &extent->sparse.header;
    old_layout = &extent->sparse.layout;
    old_host_size = extent->host.size_bytes;
    if ((old_host_size < (uint64_t)VMDK_HEADER_SIZE) ||
        ((old_host_size % (uint64_t)VMDK_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    old_host_sectors = old_host_size / (uint64_t)VMDK_SECTOR_SIZE;
    old_capacity_sectors = old_header->capacity_sectors;
    if ((old_capacity_sectors == 0U) ||
        (vmdk_sectors_to_bytes(
             old_capacity_sectors,
             &old_capacity_bytes) == 0)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    grain_sectors = (uint32_t)old_header->grain_size_sectors;
    num_gtes = old_header->num_gtes_per_gt;
    grain_bytes = old_header->grain_size_sectors * (uint64_t)VMDK_SECTOR_SIZE;

    status = vmdk_rebuild_plan_build(
        old_header,
        old_host_sectors,
        new_capacity_sectors,
        &plan);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    has_redundant = ((plan.header.flags & VMDK_FLAG_REDUNDANT_GD) != 0U);

    status = vmdk_temp_file_create(
        disk->path,
        "rebuild",
        temp_path,
        sizeof(temp_path),
        &temp_stream);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    temp_created = 1;
    memset(&temp_host, 0, sizeof(temp_host));
    temp_host.stream = temp_stream;
    temp_host.size_bytes = 0U;
    temp_host.read_only = 0;

    status = vmdk_rebuild_write_metadata(
        &temp_host,
        &extent->host,
        &plan.header,
        &plan.layout,
        new_capacity_sectors,
        patch_descriptor_size,
        plan.gd_offset,
        plan.rgd_offset,
        plan.gd_entries,
        plan.rgd_entries);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }

    old_gt_bytes =
        (size_t)old_layout->gt_sectors * (size_t)VMDK_SECTOR_SIZE;
    new_gt_bytes =
        (size_t)plan.layout.gt_sectors * (size_t)VMDK_SECTOR_SIZE;
    old_gt_buf = (unsigned char*)calloc(
        1U,
        (old_gt_bytes > new_gt_bytes) ? old_gt_bytes : new_gt_bytes);
    new_gt_buf = (unsigned char*)calloc(1U, new_gt_bytes);
    if ((old_gt_buf == NULL) || (new_gt_buf == NULL)) {
        status = IMG_STATUS_NO_MEMORY;
        goto cleanup;
    }
    if ((new_gt_bytes < ((size_t)num_gtes * 4U)) ||
        (old_gt_bytes < ((size_t)num_gtes * 4U))) {
        status = IMG_STATUS_LAYOUT_ERROR;
        goto cleanup;
    }
    old_allocated_grains = extent->sparse.allocated_grains;
    next_sector = plan.grain_offset;

    for (gt_index = 0U; gt_index < plan.layout.gt_count; ++gt_index) {
        int have_old_gt = 0;
        uint64_t entry;

        memset(new_gt_buf, 0, new_gt_bytes);
        if (gt_index < old_layout->gt_count) {
            uint64_t old_gt_sector =
                (uint64_t)extent->sparse.gd_entries[gt_index];

            if ((old_gt_sector > old_host_sectors) ||
                (old_layout->gt_sectors >
                 (old_host_sectors - old_gt_sector))) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            status = vmdk_host_read_at(
                &extent->host,
                old_gt_sector * (uint64_t)VMDK_SECTOR_SIZE,
                old_gt_buf,
                old_gt_bytes);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
            have_old_gt = 1;
        }

        for (entry = 0U; entry < (uint64_t)num_gtes; ++entry) {
            uint64_t grain_index =
                (gt_index * (uint64_t)num_gtes) + entry;
            uint32_t new_gte = 0U;

            if (grain_index >= plan.layout.grain_count) {
                continue;
            }
            if (have_old_gt != 0) {
                uint32_t old_gte =
                    vmdk_read_le32(old_gt_buf + (size_t)(entry * 4U));

                if (grain_index < old_layout->grain_count) {
                    if (old_gte == 1U) {
                        if (vmdk_sparse_zeroed_grain_enabled(old_header) == 0) {
                            status = IMG_STATUS_LAYOUT_ERROR;
                            goto cleanup;
                        }
                        new_gte = 1U;
                    } else if (old_gte > 1U) {
                        uint64_t old_sector = 0U;
                        uint64_t grain_offset_bytes;
                        uint64_t old_visible;
                        uint64_t new_visible;
                        uint64_t content_bytes;
                        int all_zero = 1;
                        int keep_grain = 1;

                        status = vmdk_sparse_gte_resolve(
                            old_header,
                            old_host_sectors,
                            old_gte,
                            &old_sector);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                        if (grain_index > (UINT64_MAX / grain_bytes)) {
                            status = IMG_STATUS_LAYOUT_ERROR;
                            goto cleanup;
                        }
                        grain_offset_bytes = grain_index * grain_bytes;
                        old_visible = (grain_offset_bytes >= old_capacity_bytes)
                            ? 0U
                            : (old_capacity_bytes - grain_offset_bytes);
                        if (old_visible > grain_bytes) {
                            old_visible = grain_bytes;
                        }
                        new_visible = (grain_offset_bytes >= new_capacity_bytes)
                            ? 0U
                            : (new_capacity_bytes - grain_offset_bytes);
                        if (new_visible > grain_bytes) {
                            new_visible = grain_bytes;
                        }
                        content_bytes = (old_visible < new_visible)
                            ? old_visible
                            : new_visible;

                        status = vmdk_rebuild_grain_all_zero(
                            &extent->host,
                            old_sector,
                            content_bytes,
                            &all_zero);
                        if (status != IMG_STATUS_OK) {
                            goto cleanup;
                        }
                        if (all_zero != 0) {
                            if (disk->parent == NULL) {
                                keep_grain = 0;
                            } else if (vmdk_sparse_zeroed_grain_enabled(
                                           &plan.header) != 0) {
                                new_gte = 1U;
                                keep_grain = 0;
                            }
                        }
                        if ((keep_grain != 0) && (disk->parent != NULL)) {
                            int equal = 0;

                            status = vmdk_rebuild_grain_matches_parent(
                                disk,
                                &extent->host,
                                old_sector,
                                grain_offset_bytes,
                                content_bytes,
                                new_visible,
                                &equal);
                            if (status != IMG_STATUS_OK) {
                                goto cleanup;
                            }
                            if (equal != 0) {
                                keep_grain = 0;
                            }
                        }
                        if (keep_grain != 0) {
                            uint64_t target_sector = next_sector;
                            uint64_t required;

                            if (target_sector >
                                (UINT64_C(0x100000000) - grain_sectors)) {
                                status = IMG_STATUS_UNSUPPORTED;
                                goto cleanup;
                            }
                            required =
                                (target_sector + grain_sectors) *
                                (uint64_t)VMDK_SECTOR_SIZE;
                            if (required > temp_host.size_bytes) {
                                status = vmdk_host_resize(&temp_host, required);
                                if (status != IMG_STATUS_OK) {
                                    goto cleanup;
                                }
                            }
                            status = vmdk_rebuild_copy_grain(
                                &extent->host,
                                old_sector,
                                &temp_host,
                                target_sector,
                                content_bytes,
                                grain_bytes);
                            if (status != IMG_STATUS_OK) {
                                goto cleanup;
                            }
                            new_gte = (uint32_t)target_sector;
                            next_sector = target_sector + grain_sectors;
                            kept_grains += 1U;
                        }
                    } else {
                        new_gte = 0U;
                    }
                } else {
                    new_gte = 0U;
                }
            }
            vmdk_write_le32(
                new_gt_buf + (size_t)(entry * 4U),
                new_gte);
        }

        status = vmdk_host_write_at(
            &temp_host,
            (uint64_t)plan.gd_entries[gt_index] * (uint64_t)VMDK_SECTOR_SIZE,
            new_gt_buf,
            new_gt_bytes);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
        if (has_redundant != 0) {
            status = vmdk_host_write_at(
                &temp_host,
                (uint64_t)plan.rgd_entries[gt_index] *
                    (uint64_t)VMDK_SECTOR_SIZE,
                new_gt_buf,
                new_gt_bytes);
            if (status != IMG_STATUS_OK) {
                goto cleanup;
            }
        }
    }

    if ((next_sector * (uint64_t)VMDK_SECTOR_SIZE) != temp_host.size_bytes) {
        status = vmdk_host_resize(
            &temp_host,
            next_sector * (uint64_t)VMDK_SECTOR_SIZE);
        if (status != IMG_STATUS_OK) {
            goto cleanup;
        }
    }
    status = vmdk_host_flush(&temp_host);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    (void)fclose(temp_stream);
    temp_stream = NULL;
    temp_host.stream = NULL;

    status = vmdk_host_flush(&extent->host);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    vmdk_host_close(&extent->host);
    status = vmdk_host_replace_file(temp_path, disk->path);
    if (status != IMG_STATUS_OK) {
        FILE* reopened = NULL;
        img_status reopen_status =
            mkfs_open_existing(disk->path, 0, &reopened);

        if (reopen_status != IMG_STATUS_OK) {
            extent->host.stream = NULL;
            extent->host.size_bytes = 0U;
            disk->write_broken = 1;
        } else {
            extent->host.stream = reopened;
            extent->host.read_only = 0;
            extent->host.size_bytes = old_host_size;
        }
        goto cleanup;
    }
    temp_created = 0;
    {
        FILE* reopened = NULL;

        status = mkfs_open_existing(disk->path, 0, &reopened);
        if (status != IMG_STATUS_OK) {
            extent->host.stream = NULL;
            extent->host.size_bytes = 0U;
            disk->write_broken = 1;
            goto cleanup;
        }
        extent->host.stream = reopened;
        extent->host.read_only = 0;
        extent->host.size_bytes =
            next_sector * (uint64_t)VMDK_SECTOR_SIZE;
    }

    vmdk_sparse_extent_release(&extent->sparse);
    extent->sparse.header = plan.header;
    extent->sparse.layout = plan.layout;
    extent->sparse.gd_entries = plan.gd_entries;
    extent->sparse.rgd_entries = plan.rgd_entries;
    plan.gd_entries = NULL;
    plan.rgd_entries = NULL;
    extent->sparse.allocated_grains = kept_grains;
    extent->sparse.next_grain_sector = next_sector;
    extent->size_sectors = new_capacity_sectors;
    disk->capacity_sectors = new_capacity_sectors;
    disk->size_bytes = new_capacity_bytes;
    disk->descriptor.extents[0].size_sectors = new_capacity_sectors;
    if (result != NULL) {
        result->old_size_bytes = old_host_size;
        result->new_size_bytes = next_sector * (uint64_t)VMDK_SECTOR_SIZE;
        result->old_allocated_grains = old_allocated_grains;
        result->new_allocated_grains = kept_grains;
        result->released_grains = (old_allocated_grains > kept_grains)
            ? (old_allocated_grains - kept_grains)
            : 0U;
    }
    status = IMG_STATUS_OK;

cleanup:
    if (temp_stream != NULL) {
        (void)fclose(temp_stream);
        temp_host.stream = NULL;
    }
    if (temp_created != 0) {
        (void)vmdk_host_remove_file(temp_path);
    }
    vmdk_rebuild_plan_release(&plan);
    free(old_gt_buf);
    free(new_gt_buf);
    return status;
}

img_status vmdk_file_compact(
    img_instance* io,
    vmdk_compact_result* result)
{
    vmdk_disk* disk;
    img_status status;

    status = vmdk_get_disk(io, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->write_broken != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if (vmdk_disk_is_monolithic_sparse(disk) == 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return vmdk_monolithic_rebuild(
        disk,
        disk->capacity_sectors,
        0,
        result);
}
