#include "internal.h"

#include <stdlib.h>
#include <string.h>

static void imgfmt_vdi_fill_file_info(
    const imgfmt_vdi_file_context* context,
    imgfmt_vdi_file_info* info)
{
    if ((context == NULL) || (info == NULL)) {
        return;
    }

    memset(info, 0, sizeof(*info));
    info->image_type = context->header.image_type;
    info->disk_size_bytes = context->header.disk_size;
    info->block_size_bytes = context->header.block_size;
    info->block_extra_bytes = context->header.block_extra;
    info->blocks_in_image = context->header.blocks_in_image;
    info->blocks_allocated = context->header.blocks_allocated;
    info->host_size_bytes = context->host_io->size_bytes;
}

img_status imgfmt_vdi_get_context(img_file* file, imgfmt_vdi_file_context** context)
{
    if ((file == NULL) || (context == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((file->read_at != vdi_file_read_at) ||
        (file->write_at != vdi_file_write_at) ||
        (file->fill_range != vdi_file_fill_range) ||
        (file->flush != vdi_file_flush) ||
        (file->close != vdi_file_close)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    *context = (imgfmt_vdi_file_context*)file->context;
    if ((*context)->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

img_status vdi_file_read_at(img_file* file, uint64_t offset, void* data, size_t length)
{
    imgfmt_vdi_file_context* context;
    unsigned char* output;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    output = (unsigned char*)data;
    remaining = (uint64_t)length;
    current_offset = offset;

    while (remaining > 0U) {
        uint32_t block_index;
        uint32_t offset_in_block;
        uint32_t block_entry;
        uint32_t chunk_size;
        uint64_t host_offset;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = imgfmt_vdi_resolve_block_read(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        if (imgfmt_vdi_block_is_unallocated(block_entry)) {
            memset(output, 0, chunk_size);
        } else {
            status = img_io_read_at(context->host_io, host_offset, output, chunk_size);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }

        current_offset += (uint64_t)chunk_size;
        output += chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

img_status vdi_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length)
{
    imgfmt_vdi_file_context* context;
    const unsigned char* input;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    input = (const unsigned char*)data;
    remaining = (uint64_t)length;
    current_offset = offset;

    while (remaining > 0U) {
        uint32_t block_index;
        uint32_t offset_in_block;
        uint32_t block_entry;
        uint32_t chunk_size;
        uint64_t host_offset;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = imgfmt_vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = img_io_write_at(context->host_io, host_offset, input, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        input += chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

img_status vdi_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value)
{
    imgfmt_vdi_file_context* context;
    uint64_t remaining;
    uint64_t current_offset;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (imgfmt_vdi_file_context*)file->context;
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    remaining = length;
    current_offset = offset;

    while (remaining > 0U) {
        uint32_t block_index;
        uint32_t offset_in_block;
        uint32_t block_entry;
        uint32_t chunk_size;
        uint64_t host_offset;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = imgfmt_vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = img_io_fill_range(context->host_io, host_offset, chunk_size, value);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

img_status vdi_file_flush(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if ((file == NULL) || (file->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (imgfmt_vdi_file_context*)file->context;
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return imgfmt_vdi_sync(context);
}

void vdi_file_close(img_file* file)
{
    imgfmt_vdi_file_context* context;

    if (file == NULL) {
        return;
    }
    if (file->context != NULL) {
        context = (imgfmt_vdi_file_context*)file->context;
        free(context->allocated_entries);
        free(context->block_map);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(file, 0, sizeof(*file));
}

img_status imgfmt_vdi_file_get_info(img_file* file, imgfmt_vdi_file_info* info)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (info == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    imgfmt_vdi_fill_file_info(context, info);
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_get_uuids(img_file* file, imgfmt_vdi_uuid_set* uuids)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (uuids == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memcpy(uuids->image_uuid, context->header.uuid_image, sizeof(uuids->image_uuid));
    memcpy(uuids->modify_uuid, context->header.uuid_last_snap, sizeof(uuids->modify_uuid));
    memcpy(uuids->link_uuid, context->header.uuid_link, sizeof(uuids->link_uuid));
    memcpy(uuids->parent_uuid, context->header.uuid_parent, sizeof(uuids->parent_uuid));
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_file_set_uuids(img_file* file, const imgfmt_vdi_uuid_set* uuids)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (uuids == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memcpy(context->header.uuid_image, uuids->image_uuid, sizeof(context->header.uuid_image));
    memcpy(context->header.uuid_last_snap, uuids->modify_uuid, sizeof(context->header.uuid_last_snap));
    memcpy(context->header.uuid_link, uuids->link_uuid, sizeof(context->header.uuid_link));
    memcpy(context->header.uuid_parent, uuids->parent_uuid, sizeof(context->header.uuid_parent));
    return imgfmt_vdi_sync(context);
}

img_status imgfmt_vdi_file_regenerate_uuids(img_file* file, uint32_t regenerate_flags)
{
    imgfmt_vdi_file_context* context;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (regenerate_flags == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_IMAGE) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_image);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_MODIFY) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_last_snap);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_LINK) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_link);
    }
    if ((regenerate_flags & IMGFMT_VDI_UUID_REGENERATE_PARENT) != 0U) {
        imgfmt_vdi_uuid_generate(context->header.uuid_parent);
    }
    return imgfmt_vdi_sync(context);
}
