#include "internal.h"

#include <stdlib.h>
#include <string.h>

uint32_t vdi_round_up_u32(uint32_t value, uint32_t alignment)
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

int vdi_is_power_of_two_u32(uint32_t value)
{
    return (value != 0U) && ((value & (value - 1U)) == 0U);
}

img_status vdi_compute_block_map_geometry(
    uint64_t disk_size_bytes,
    uint32_t block_size,
    uint32_t* blocks_in_image,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes)
{
    uint64_t blocks64;
    uint64_t map_bytes64;
    uint32_t padded_bytes;

    if ((blocks_in_image == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    blocks64 = disk_size_bytes / block_size;
    if ((disk_size_bytes % block_size) != 0U) {
        blocks64 += 1U;
    }
    if ((blocks64 == 0U) || (blocks64 > UINT32_MAX)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    map_bytes64 = blocks64 * (uint64_t)sizeof(uint32_t);
    if (map_bytes64 > UINT32_MAX) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    padded_bytes = vdi_round_up_u32((uint32_t)map_bytes64, VDI_SECTOR_SIZE);
    if (padded_bytes < (uint32_t)map_bytes64) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *blocks_in_image = (uint32_t)blocks64;
    *block_map_bytes = (uint32_t)map_bytes64;
    *block_map_padded_bytes = padded_bytes;
    return IMG_STATUS_OK;
}

/*
 * Compute the end of the data region from the block map.  The block map is
 * allowed to be sparse: physical entries that no logical block references are
 * holes and do not count towards blocks_allocated, so the end of the region is
 * described by the highest referenced entry, not by the allocation count.  The
 * optional allocated_entries array receives the duplicate check as a side
 * effect; callers that only need the extent may pass NULL.
 */
img_status vdi_block_map_data_end(
    const vdi_file_context* context,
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
        if (!vdi_block_entry_is_valid(entry, context->header.blocks_in_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vdi_block_is_allocated(entry)) {
            continue;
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

img_status vdi_rebuild_allocation_state(vdi_file_context* context)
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

    status = vdi_block_map_data_end(
        context,
        context->block_map,
        context->allocated_entries,
        &data_end);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (data_end > context->host.size_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    context->next_block_entry = 0U;
    while ((context->next_block_entry < context->header.blocks_in_image) &&
           (context->allocated_entries[context->next_block_entry] != 0U)) {
        context->next_block_entry += 1U;
    }
    return IMG_STATUS_OK;
}

int vdi_create_has_parent_path(const vdi_file_options* options)
{
    return (options != NULL) &&
           (options->has_create_parent_path != 0) &&
           (options->create_parent_path != NULL) &&
           (options->create_parent_path[0] != '\0');
}

static uint32_t vdi_get_create_image_type(const vdi_file_options* options)
{
    if (options->has_create_image_type != 0) {
        return options->create_image_type;
    }
    return VDI_IMAGE_TYPE_NORMAL;
}

static uint32_t vdi_get_create_block_size(const vdi_file_options* options)
{
    if (options->has_create_block_size != 0) {
        return options->create_block_size_bytes;
    }
    return VDI_DEFAULT_BLOCK_SIZE;
}

static uint32_t vdi_get_create_block_extra(const vdi_file_options* options)
{
    if (options->has_create_block_extra != 0) {
        return options->create_block_extra_bytes;
    }
    return 0U;
}

img_status vdi_calculate_layout(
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
    uint32_t raw_offset_bmap;
    uint32_t raw_offset_data;
    img_status status;

    if ((blocks_in_image == NULL) ||
        (block_map_bytes == NULL) ||
        (block_map_padded_bytes == NULL) ||
        (offset_bmap == NULL) ||
        (offset_data == NULL) ||
        (total_block_span == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((disk_size_bytes == 0U) ||
        ((disk_size_bytes % VDI_SECTOR_SIZE) != 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (!vdi_is_valid_block_geometry(block_size, block_extra)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((data_alignment == 0U) || !vdi_is_power_of_two_u32(data_alignment)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vdi_compute_block_map_geometry(
        disk_size_bytes,
        block_size,
        blocks_in_image,
        block_map_bytes,
        block_map_padded_bytes);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *total_block_span = block_size + block_extra;

    raw_offset_bmap = vdi_round_up_u32(
        VDI_PRE_HEADER_SIZE + VDI_HEADER_SIZE_UINT32,
        data_alignment);
    if (raw_offset_bmap < (VDI_PRE_HEADER_SIZE + VDI_HEADER_SIZE_UINT32)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    raw_offset_data = vdi_round_up_u32(
        raw_offset_bmap + *block_map_bytes,
        data_alignment);
    if (raw_offset_data < raw_offset_bmap) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    *offset_bmap = raw_offset_bmap;
    *offset_data = raw_offset_data;
    return IMG_STATUS_OK;
}

uint64_t vdi_get_block_host_base(
    const vdi_file_context* context,
    uint32_t block_entry)
{
    return (uint64_t)context->header.offset_data +
           ((uint64_t)block_entry * (uint64_t)context->total_block_span);
}

img_status vdi_get_block_data_offset(
    const vdi_file_context* context,
    uint32_t block_entry,
    uint64_t* data_offset)
{
    if ((context == NULL) || (data_offset == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (block_entry >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *data_offset = vdi_get_block_host_base(context, block_entry) +
                   (uint64_t)context->header.block_extra;
    return IMG_STATUS_OK;
}

static img_status vdi_resolve_create_parent(
    const vdi_file_options* options,
    uint32_t image_type,
    uint64_t* disk_size_in_out,
    uint32_t* block_size_in_out,
    unsigned char parent_uuid[16],
    unsigned char parent_modify_uuid[16])
{
    int has_parent_path;
    int has_parent_uuid;
    int has_parent_modify;

    vdi_zero_uuid(parent_uuid);
    vdi_zero_uuid(parent_modify_uuid);
    has_parent_path = vdi_create_has_parent_path(options);
    has_parent_uuid = options->has_create_parent_image_uuid != 0;
    has_parent_modify = options->has_create_parent_modify_uuid != 0;

    if (image_type != VDI_IMAGE_TYPE_DIFF) {
        if (has_parent_path || has_parent_uuid || has_parent_modify) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        if ((options->has_create_disk_size == 0) ||
            (options->create_disk_size_bytes == 0U)) {
            return IMG_STATUS_INVALID_ARGUMENT;
        }
        *disk_size_in_out = options->create_disk_size_bytes;
        *block_size_in_out = vdi_get_create_block_size(options);
        return IMG_STATUS_OK;
    }

    if (has_parent_path) {
        vdi_file_context* parent = NULL;
        img_status status;

        status = vdi_open_existing_context(options->create_parent_path, 1, NULL, &parent);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if ((options->has_create_disk_size != 0) &&
            (options->create_disk_size_bytes != parent->header.disk_size)) {
            status = IMG_STATUS_LAYOUT_ERROR;
        } else if ((options->has_create_block_size != 0) &&
                   (options->create_block_size_bytes != parent->header.block_size)) {
            status = IMG_STATUS_LAYOUT_ERROR;
        } else if (has_parent_uuid &&
                   (memcmp(
                        options->create_parent_image_uuid,
                        parent->header.uuid_create,
                        16U) != 0)) {
            status = IMG_STATUS_LAYOUT_ERROR;
        }
        if (status == IMG_STATUS_OK) {
            memcpy(parent_uuid, parent->header.uuid_create, 16U);
            if (has_parent_modify) {
                memcpy(parent_modify_uuid, options->create_parent_modify_uuid, 16U);
            } else {
                memcpy(parent_modify_uuid, parent->header.uuid_modify, 16U);
            }
            *disk_size_in_out = parent->header.disk_size;
            *block_size_in_out = parent->header.block_size;
        }
        vdi_context_free(parent);
        return status;
    }

    if (!has_parent_uuid ||
        vdi_uuid_is_zero(options->create_parent_image_uuid)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((options->has_create_disk_size == 0) ||
        (options->create_disk_size_bytes == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    memcpy(parent_uuid, options->create_parent_image_uuid, 16U);
    if (has_parent_modify) {
        memcpy(parent_modify_uuid, options->create_parent_modify_uuid, 16U);
    }
    *disk_size_in_out = options->create_disk_size_bytes;
    *block_size_in_out = vdi_get_create_block_size(options);
    return IMG_STATUS_OK;
}

img_status vdi_prepare_layout(
    vdi_file_context* context,
    const vdi_file_options* options)
{
    unsigned char parent_uuid[16];
    unsigned char parent_modify_uuid[16];
    uint32_t image_type;
    uint32_t block_size;
    uint32_t block_extra;
    uint64_t disk_size;
    uint32_t blocks_in_image;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t offset_bmap;
    uint32_t offset_data;
    uint32_t total_block_span;
    img_status status;

    if ((context == NULL) || (options == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    image_type = vdi_get_create_image_type(options);
    if (!vdi_is_supported_image_type(image_type)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    status = vdi_resolve_create_parent(
        options,
        image_type,
        &disk_size,
        &block_size,
        parent_uuid,
        parent_modify_uuid);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    block_extra = vdi_get_create_block_extra(options);
    if ((block_size < VDI_CREATE_BLOCK_SIZE_MIN) ||
        (block_size > VDI_CREATE_BLOCK_SIZE_MAX)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vdi_calculate_layout(
        disk_size,
        block_size,
        block_extra,
        VDI_DATA_ALIGNMENT,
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
        VDI_FILE_INFO,
        sizeof(VDI_FILE_INFO) - 1U);
    context->pre_header.signature = VDI_SIGNATURE;
    context->pre_header.version = VDI_VERSION_UINT32;

    memset(&context->header, 0, sizeof(context->header));
    context->header.header_size = VDI_HEADER_SIZE_UINT32;
    context->header.image_type = image_type;
    context->header.image_flags = 0U;
    context->header.offset_bmap = offset_bmap;
    context->header.offset_data = offset_data;
    context->header.sector_size = VDI_SECTOR_SIZE;
    context->header.disk_size = disk_size;
    context->header.block_size = block_size;
    context->header.block_extra = block_extra;
    context->header.blocks_in_image = blocks_in_image;
    context->header.blocks_allocated =
        (image_type == VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    context->header.lchs_sector_size = VDI_SECTOR_SIZE;
    vdi_uuid_generate(context->header.uuid_create);
    vdi_uuid_generate(context->header.uuid_modify);
    memcpy(context->header.uuid_linkage, parent_uuid, sizeof(context->header.uuid_linkage));
    memcpy(context->header.uuid_parent_modify, parent_modify_uuid, sizeof(context->header.uuid_parent_modify));

    context->block_map_bytes = block_map_bytes;
    context->block_map_padded_bytes = block_map_padded_bytes;
    context->total_block_span = total_block_span;
    context->next_block_entry =
        (image_type == VDI_IMAGE_TYPE_FIXED) ? blocks_in_image : 0U;
    return IMG_STATUS_OK;
}

img_status vdi_write_initial_layout(vdi_file_context* context)
{
    uint32_t index;
    uint32_t blocks_in_image = context->header.blocks_in_image;
    uint32_t image_type = context->header.image_type;
    uint64_t initial_size = context->header.offset_data;
    img_status status;

    context->block_map = (uint32_t*)calloc((size_t)blocks_in_image, sizeof(uint32_t));
    if (context->block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    for (index = 0U; index < blocks_in_image; ++index) {
        if (image_type == VDI_IMAGE_TYPE_FIXED) {
            context->block_map[index] = index;
        } else {
            context->block_map[index] = VDI_BLOCK_FREE;
        }
    }

    if (image_type == VDI_IMAGE_TYPE_FIXED) {
        initial_size += (uint64_t)blocks_in_image * (uint64_t)context->total_block_span;
    }
    if (initial_size > context->host.size_bytes) {
        status = vdi_host_resize(&context->host, initial_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_sync(context);
}
