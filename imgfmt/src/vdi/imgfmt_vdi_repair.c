#include "imgfmt_vdi_internal.h"
#include "imgfmt_vdi_open.h"

#include <stdlib.h>
#include <string.h>




static void imgfmt_vdi_fill_repair_result(
    const imgfmt_vdi_file_context* context,
    uint32_t applied_flags,
    imgfmt_vdi_repair_result* result)
{
    if ((context == NULL) || (result == NULL)) {
        return;
    }

    memset(result, 0, sizeof(*result));
    result->applied_flags = applied_flags;
    result->blocks_allocated = context->header.blocks_allocated;
    result->host_size_bytes = context->host_io->size_bytes;
}



img_status imgfmt_vdi_build_reverse_block_map(
    const imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map)
{
    uint32_t block_index;
    uint32_t entry;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        reverse_block_map[block_index] = IMGFMT_VDI_BLOCK_FREE;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        entry = context->block_map[block_index];
        if (imgfmt_vdi_block_is_unallocated(entry)) {
            continue;
        }
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (reverse_block_map[entry] != IMGFMT_VDI_BLOCK_FREE) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        reverse_block_map[entry] = block_index;
    }
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_copy_host_range(
    img_io* host_io,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length)
{
    unsigned char buffer[64U * 1024U];
    uint64_t copied;

    if (host_io == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    copied = 0U;
    while (copied < length) {
        size_t chunk_size = sizeof(buffer);
        img_status status;

        if ((uint64_t)chunk_size > (length - copied)) {
            chunk_size = (size_t)(length - copied);
        }
        status = img_io_read_at(host_io, src_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = img_io_write_at(host_io, dst_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        copied += (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_block_data_is_zero(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero)
{
    unsigned char buffer[64U * 1024U];
    uint64_t base_offset;
    uint64_t remaining;
    uint64_t current_offset;

    if ((context == NULL) || (is_zero == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *is_zero = 1;
    base_offset = imgfmt_vdi_get_block_host_base(context, block_entry) +
                  (uint64_t)context->header.block_extra;
    remaining = context->header.block_size;
    current_offset = base_offset;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        uint32_t index;
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = img_io_read_at(context->host_io, current_offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (index = 0U; index < chunk_size; ++index) {
            if (buffer[index] != 0U) {
                *is_zero = 0;
                return IMG_STATUS_OK;
            }
        }
        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_discard_block_with_reverse_map(
    imgfmt_vdi_file_context* context,
    uint32_t logical_block_index,
    uint32_t* reverse_block_map)
{
    uint32_t entry;
    uint32_t last_entry;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (logical_block_index >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = context->block_map[logical_block_index];
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        context->block_map[logical_block_index] = IMGFMT_VDI_BLOCK_ZERO;
        return IMG_STATUS_OK;
    }
    if ((context->header.blocks_allocated == 0U) || (entry >= context->header.blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    last_entry = context->header.blocks_in_image;
    while (last_entry > 0U) {
        last_entry -= 1U;
        if (reverse_block_map[last_entry] != IMGFMT_VDI_BLOCK_FREE) {
            break;
        }
    }
    if (reverse_block_map[last_entry] == IMGFMT_VDI_BLOCK_FREE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (entry != last_entry) {
        uint32_t moved_logical_block = reverse_block_map[last_entry];
        img_status status;

        if (moved_logical_block >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = imgfmt_vdi_copy_host_range(
            context->host_io,
            imgfmt_vdi_get_block_host_base(context, entry),
            imgfmt_vdi_get_block_host_base(context, last_entry),
            context->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[moved_logical_block] = entry;
        reverse_block_map[entry] = moved_logical_block;
    }

    reverse_block_map[last_entry] = IMGFMT_VDI_BLOCK_FREE;
    context->block_map[logical_block_index] = IMGFMT_VDI_BLOCK_ZERO;
    context->header.blocks_allocated -= 1U;
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_pack_allocated_entries(
    imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map)
{
    uint32_t hole_index;
    uint32_t highest_used_plus_one;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    highest_used_plus_one = context->header.blocks_in_image;
    while (highest_used_plus_one > 0U) {
        if (reverse_block_map[highest_used_plus_one - 1U] != IMGFMT_VDI_BLOCK_FREE) {
            break;
        }
        highest_used_plus_one -= 1U;
    }

    for (hole_index = 0U;
         (hole_index < context->header.blocks_allocated) &&
         (hole_index < highest_used_plus_one);
         ++hole_index) {
        img_status status;
        uint32_t source_entry;
        uint32_t moved_logical_block;

        if (reverse_block_map[hole_index] != IMGFMT_VDI_BLOCK_FREE) {
            continue;
        }
        while (highest_used_plus_one > 0U) {
            if (reverse_block_map[highest_used_plus_one - 1U] != IMGFMT_VDI_BLOCK_FREE) {
                break;
            }
            highest_used_plus_one -= 1U;
        }
        if ((highest_used_plus_one == 0U) || ((highest_used_plus_one - 1U) <= hole_index)) {
            break;
        }

        source_entry = highest_used_plus_one - 1U;
        moved_logical_block = reverse_block_map[source_entry];
        if (moved_logical_block >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }

        status = imgfmt_vdi_copy_host_range(
            context->host_io,
            imgfmt_vdi_get_block_host_base(context, hole_index),
            imgfmt_vdi_get_block_host_base(context, source_entry),
            context->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[moved_logical_block] = hole_index;
        reverse_block_map[hole_index] = moved_logical_block;
        reverse_block_map[source_entry] = IMGFMT_VDI_BLOCK_FREE;
    }

    return IMG_STATUS_OK;
}


img_status imgfmt_vdi_file_check_and_repair(
    img_file* file,
    uint32_t repair_flags,
    imgfmt_vdi_repair_result* result)
{
    imgfmt_vdi_file_context* context;
    uint32_t applied_flags = 0U;
    uint32_t* reverse_block_map = NULL;
    uint32_t actual_allocated = 0U;
    uint32_t block_index;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    if (context->header.image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
        uint64_t required_size = (uint64_t)context->header.offset_data +
                                 ((uint64_t)context->header.blocks_in_image *
                                  (uint64_t)context->total_block_span);

        if (context->host_io->size_bytes < required_size) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
            if (context->block_map[block_index] != block_index) {
                if ((repair_flags & IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP) == 0U) {
                    free(reverse_block_map);
                    return IMG_STATUS_LAYOUT_ERROR;
                }
                context->block_map[block_index] = block_index;
                applied_flags |= IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP;
            }
        }
        if (context->header.blocks_allocated != context->header.blocks_in_image) {
            if ((repair_flags & IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED) == 0U) {
                free(reverse_block_map);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            context->header.blocks_allocated = context->header.blocks_in_image;
            applied_flags |= IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED;
        }
    }

    status = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        if (reverse_block_map[block_index] != IMGFMT_VDI_BLOCK_FREE) {
            actual_allocated += 1U;
        }
    }
    if (actual_allocated != context->header.blocks_allocated) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        context->header.blocks_allocated = actual_allocated;
        applied_flags |= IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED;
    }

    if (imgfmt_vdi_uuid_is_zero(context->header.uuid_image)) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_uuid_generate(context->header.uuid_image);
        applied_flags |= IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO;
    }
    if (imgfmt_vdi_uuid_is_zero(context->header.uuid_last_snap)) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
        applied_flags |= IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO;
    }
    if ((!imgfmt_vdi_uuid_is_zero(context->header.uuid_link)) ||
        (!imgfmt_vdi_uuid_is_zero(context->header.uuid_parent))) {
        if ((repair_flags & IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE) == 0U) {
            free(reverse_block_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        imgfmt_vdi_zero_uuid(context->header.uuid_link);
        imgfmt_vdi_zero_uuid(context->header.uuid_parent);
        applied_flags |= IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE;
    }

    free(reverse_block_map);
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (applied_flags != 0U) {
        imgfmt_vdi_mark_modified(context);
        status = imgfmt_vdi_sync(context);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    imgfmt_vdi_fill_repair_result(context, applied_flags, result);
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_discard_range(img_file* file, uint64_t offset, uint64_t length)
{
    imgfmt_vdi_file_context* context;
    uint32_t* reverse_block_map = NULL;
    uint64_t remaining;
    uint64_t current_offset;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((offset >= file->size_bytes) || (length > (file->size_bytes - offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = imgfmt_vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }

    remaining = length;
    current_offset = offset;
    while (remaining > 0U) {
        uint32_t block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        uint32_t offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        uint32_t chunk_size = context->header.block_size - offset_in_block;
        uint32_t block_entry = context->block_map[block_index];

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }
        if ((offset_in_block == 0U) && (chunk_size == context->header.block_size)) {
            status = imgfmt_vdi_discard_block_with_reverse_map(
                context,
                block_index,
                reverse_block_map);
            if (status != IMG_STATUS_OK) {
                free(reverse_block_map);
                return status;
            }
        } else if (!imgfmt_vdi_block_is_unallocated(block_entry)) {
            status = img_io_fill_range(
                context->host_io,
                imgfmt_vdi_get_block_host_base(context, block_entry) +
                    (uint64_t)context->header.block_extra +
                    (uint64_t)offset_in_block,
                chunk_size,
                0U);
            if (status != IMG_STATUS_OK) {
                free(reverse_block_map);
                return status;
            }
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    status = imgfmt_vdi_pack_allocated_entries(context, reverse_block_map);
    free(reverse_block_map);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = img_io_resize(
        context->host_io,
        (uint64_t)context->header.offset_data +
            ((uint64_t)context->header.blocks_allocated * (uint64_t)context->total_block_span));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    imgfmt_vdi_mark_modified(context);
    return imgfmt_vdi_sync(context);
}

