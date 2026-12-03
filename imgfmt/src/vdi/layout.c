#include "internal.h"

#include <stdlib.h>
#include <string.h>

static uint32_t imgfmt_vdi_round_up_u32(uint32_t value, uint32_t alignment)
{
    uint32_t remainder;

    if (alignment == 0U) {
        return value;
    }
    remainder = value % alignment;
    if (remainder == 0U) {
        return value;
    }
    return value + (alignment - remainder);
}

static int imgfmt_vdi_is_power_of_two_u32(uint32_t value)
{
    return (value != 0U) && ((value & (value - 1U)) == 0U);
}

/*
 * Compute the end of the data region from the block map.  The block map is
 * allowed to be sparse: physical entries that no logical block references are
 * holes and do not count towards blocks_allocated, so the end of the region is
 * described by the highest referenced entry, not by the allocation count.  The
 * optional allocated_entries array receives the duplicate check as a side
 * effect; callers that only need the extent may pass NULL.
 */
img_status imgfmt_vdi_block_map_data_end(
    const imgfmt_vdi_file_context* context,
    const uint32_t* block_map,
    unsigned char* allocated_entries,
    uint64_t* data_end)
{
    uint32_t block_index;
    uint32_t entry;
    uint32_t used_count;
    uint32_t max_entry;

    if ((context == NULL) || (block_map == NULL) || (data_end == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->header.blocks_in_image == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->total_block_span == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    used_count = 0U;
    max_entry = 0U;
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        entry = block_map[block_index];
        if (imgfmt_vdi_block_is_unallocated(entry)) {
            continue;
        }
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (allocated_entries != NULL) {
            if (allocated_entries[entry] != 0U) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            allocated_entries[entry] = 1U;
        }
        used_count += 1U;
        if (entry > max_entry) {
            max_entry = entry;
        }
    }

    if (used_count != context->header.blocks_allocated) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (used_count == 0U) {
        *data_end = (uint64_t)context->header.offset_data;
        return IMG_STATUS_OK;
    }
    if (((uint64_t)max_entry + 1U) >
        ((UINT64_MAX - (uint64_t)context->header.offset_data) /
         (uint64_t)context->total_block_span)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *data_end = (uint64_t)context->header.offset_data +
                (((uint64_t)max_entry + 1U) * (uint64_t)context->total_block_span);
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_rebuild_allocation_state(imgfmt_vdi_file_context* context)
{
    uint64_t data_end;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    free(context->allocated_entries);
    context->allocated_entries = NULL;
    context->next_block_entry = context->header.blocks_in_image;

    if (context->header.blocks_in_image == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    context->allocated_entries = (unsigned char*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(unsigned char));
    if (context->allocated_entries == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    status = imgfmt_vdi_block_map_data_end(
        context,
        context->block_map,
        context->allocated_entries,
        &data_end);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (data_end > context->host_io->size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    context->next_block_entry = 0U;
    while ((context->next_block_entry < context->header.blocks_in_image) &&
           (context->allocated_entries[context->next_block_entry] != 0U)) {
        context->next_block_entry += 1U;
    }
    return IMG_STATUS_OK;
}

static uint32_t imgfmt_vdi_get_create_image_type(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_image_type) {
        return options->create_image_type;
    }
    return IMGFMT_VDI_IMAGE_TYPE_DYNAMIC;
}

static uint32_t imgfmt_vdi_get_create_block_size(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_block_size) {
        return options->create_block_size_bytes;
    }
    return IMGFMT_VDI_DEFAULT_BLOCK_SIZE;
}

static uint32_t imgfmt_vdi_get_create_block_extra(const imgfmt_vdi_file_options* options)
{
    if ((options != NULL) && options->has_create_block_extra) {
        return options->create_block_extra_bytes;
    }
    return 0U;
}

img_status imgfmt_vdi_calculate_layout(
    uint64_t disk_size_bytes,
    uint32_t block_size,
    uint32_t block_extra,
    uint32_t data_alignment,
    uint32_t* blocks_in_image,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes,
    uint32_t* offset_bmap,
    uint32_t* offset_data,
    uint32_t* total_block_span)
{
    uint64_t blocks64;
    uint64_t map_bytes64;
    uint32_t raw_offset_bmap;
    uint32_t raw_offset_data;

    if ((blocks_in_image == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL) ||
        (offset_bmap == NULL) ||
        (offset_data == NULL) ||
        (total_block_span == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (disk_size_bytes == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((disk_size_bytes % IMGFMT_VDI_SECTOR_SIZE) != 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!imgfmt_vdi_is_power_of_two_u32(block_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_extra != 0U) {
        if (!imgfmt_vdi_is_power_of_two_u32(block_extra)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
    }
    if ((data_alignment == 0U) || !imgfmt_vdi_is_power_of_two_u32(data_alignment)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    blocks64 = disk_size_bytes / block_size;
    if ((disk_size_bytes % block_size) != 0U) {
        blocks64 += 1U;
    }
    if ((blocks64 == 0U) || (blocks64 > UINT32_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *total_block_span = block_size + block_extra;
    if (*total_block_span < block_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    map_bytes64 = blocks64 * (uint64_t)sizeof(uint32_t);
    if (map_bytes64 > UINT32_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *blocks_in_image = (uint32_t)blocks64;
    *block_map_bytes = (uint32_t)map_bytes64;
    *block_map_padded_bytes = imgfmt_vdi_round_up_u32(*block_map_bytes, IMGFMT_VDI_SECTOR_SIZE);

    raw_offset_bmap = imgfmt_vdi_round_up_u32(
        IMGFMT_VDI_PRE_HEADER_SIZE + IMGFMT_VDI_HEADER_SIZE_UINT32,
        data_alignment);
    if (raw_offset_bmap < (IMGFMT_VDI_PRE_HEADER_SIZE + IMGFMT_VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    raw_offset_data = imgfmt_vdi_round_up_u32(
        raw_offset_bmap + *block_map_bytes,
        data_alignment);
    if (raw_offset_data < raw_offset_bmap) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *offset_bmap = raw_offset_bmap;
    *offset_data = raw_offset_data;
    return IMG_STATUS_OK;
}

uint64_t imgfmt_vdi_get_block_host_base(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry)
{
    return (uint64_t)context->header.offset_data +
           ((uint64_t)block_entry * (uint64_t)context->total_block_span);
}

img_status imgfmt_vdi_resolve_block_read(
    const imgfmt_vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t* block_entry,
    uint64_t* host_offset)
{
    uint32_t entry;

    if ((context == NULL) || (block_entry == NULL) || (host_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_index >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = context->block_map[block_index];
    *block_entry = entry;
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        *host_offset = 0U;
        return IMG_STATUS_OK;
    }
    if (entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *host_offset = imgfmt_vdi_get_block_host_base(context, entry) +
                   (uint64_t)context->header.block_extra +
                   (uint64_t)offset_in_block;
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_resolve_block_write(
    imgfmt_vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t* block_entry,
    uint64_t* host_offset)
{
    uint32_t entry;

    if ((context == NULL) || (block_entry == NULL) || (host_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_index >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = context->block_map[block_index];
    if (imgfmt_vdi_block_is_unallocated(entry)) {
        img_status status;
        uint64_t required_size;
        uint64_t block_base;

        if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (context->header.blocks_allocated >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }

        entry = context->next_block_entry;
        block_base = imgfmt_vdi_get_block_host_base(context, entry);
        required_size = block_base + (uint64_t)context->total_block_span;
        if (required_size > context->host_io->size_bytes) {
            if (context->host_io->resize == NULL) {
                return IMG_STATUS_INVALID_ARGUMENT;
            }
            status = img_io_resize(context->host_io, required_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }

        if (context->header.block_extra != 0U) {
            status = img_io_fill_range(
                context->host_io,
                block_base,
                context->header.block_extra,
                0U);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        status = img_io_fill_range(
            context->host_io,
            block_base + (uint64_t)context->header.block_extra,
            context->header.block_size,
            0U);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        context->block_map[block_index] = entry;
        context->allocated_entries[entry] = 1U;
        context->header.blocks_allocated += 1U;
        context->next_block_entry = entry + 1U;
        while ((context->next_block_entry < context->header.blocks_in_image) &&
               (context->allocated_entries[context->next_block_entry] != 0U)) {
            context->next_block_entry += 1U;
        }
    }

    if (entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *block_entry = entry;
    *host_offset = imgfmt_vdi_get_block_host_base(context, entry) +
                   (uint64_t)context->header.block_extra +
                   (uint64_t)offset_in_block;
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_initialize_layout(
    imgfmt_vdi_file_context* context,
    const imgfmt_vdi_file_options* options)
{
    uint32_t image_type;
    uint32_t block_size;
    uint32_t block_extra;
    uint32_t blocks_in_image;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t offset_bmap;
    uint32_t offset_data;
    uint32_t total_block_span;
    uint32_t index;
    uint64_t initial_size;
    img_status status;

    if ((context == NULL) || (options == NULL) || !options->has_create_disk_size) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    image_type = imgfmt_vdi_get_create_image_type(options);
    block_size = imgfmt_vdi_get_create_block_size(options);
    block_extra = imgfmt_vdi_get_create_block_extra(options);
    if (!imgfmt_vdi_is_supported_image_type(image_type)) {
        return IMG_STATUS_UNSUPPORTED;
    }

    status = imgfmt_vdi_calculate_layout(
        options->create_disk_size_bytes,
        block_size,
        block_extra,
        IMGFMT_VDI_DATA_ALIGNMENT,
        &blocks_in_image,
        &block_map_bytes,
        &block_map_padded_bytes,
        &offset_bmap,
        &offset_data,
        &total_block_span);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    memset(&context->pre_header, 0, sizeof(context->pre_header));
    memcpy(
        context->pre_header.text,
        IMGFMT_VDI_FILE_INFO,
        sizeof(IMGFMT_VDI_FILE_INFO) - 1U);
    context->pre_header.signature = IMGFMT_VDI_SIGNATURE;
    context->pre_header.version = IMGFMT_VDI_VERSION_UINT32;

    memset(&context->header, 0, sizeof(context->header));
    context->header.header_size = IMGFMT_VDI_HEADER_SIZE_UINT32;
    context->header.image_type = image_type;
    context->header.image_flags = 0U;
    context->header.offset_bmap = offset_bmap;
    context->header.offset_data = offset_data;
    context->header.sector_size = IMGFMT_VDI_SECTOR_SIZE;
    context->header.disk_size = options->create_disk_size_bytes;
    context->header.block_size = block_size;
    context->header.block_extra = block_extra;
    context->header.blocks_in_image = blocks_in_image;
    context->header.blocks_allocated =
        (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    context->header.lchs_sector_size = IMGFMT_VDI_SECTOR_SIZE;
    imgfmt_vdi_uuid_generate(context->header.uuid_image);
    imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
    imgfmt_vdi_zero_uuid(context->header.uuid_link);
    imgfmt_vdi_zero_uuid(context->header.uuid_parent);

    context->block_map_bytes = block_map_bytes;
    context->block_map_padded_bytes = block_map_padded_bytes;
    context->total_block_span = total_block_span;
    context->next_block_entry =
        (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    context->block_map = (uint32_t*)calloc((size_t)blocks_in_image, sizeof(uint32_t));
    if (context->block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    for (index = 0U; index < blocks_in_image; ++index) {
        if (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
            context->block_map[index] = index;
        } else {
            context->block_map[index] = IMGFMT_VDI_BLOCK_FREE;
        }
    }

    initial_size = (uint64_t)offset_data;
    if (image_type == IMGFMT_VDI_IMAGE_TYPE_FIXED) {
        initial_size += (uint64_t)blocks_in_image * (uint64_t)total_block_span;
    }
    if (initial_size > context->host_io->size_bytes) {
        status = img_io_resize(context->host_io, initial_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = imgfmt_vdi_store_pre_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_store_header(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = imgfmt_vdi_store_block_map(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(context->host_io);
}
