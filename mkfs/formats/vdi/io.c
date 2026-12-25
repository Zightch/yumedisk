#include "internal.h"

#include <stdlib.h>
#include <string.h>

static void vdi_fill_file_info(
    const vdi_file_context* context,
    vdi_file_info* info)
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
    info->host_size_bytes = context->host.size_bytes;
}

static img_status vdi_context_from_io(img_io* io, vdi_file_context** context)
{
    vdi_file_context* found;

    if ((io == NULL) || (context == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    found = (vdi_file_context*)io->context;
    if (found->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *context = found;
    return IMG_STATUS_OK;
}

img_status vdi_get_context(img_io* io, vdi_file_context** context)
{
    vdi_file_context* found;
    img_status status;

    status = vdi_context_from_io(io, &found);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (found->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    *context = found;
    return IMG_STATUS_OK;
}

img_status vdi_io_read_at(img_io* io, uint64_t offset, void* data, size_t length)
{
    vdi_file_context* context;
    unsigned char* output;
    uint64_t remaining;
    uint64_t current_offset;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (vdi_file_context*)io->context;
    if (context->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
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

        status = vdi_resolve_block_read(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        if (vdi_block_is_unallocated(block_entry)) {
            memset(output, 0, chunk_size);
        } else {
            status = vdi_host_read_at(&context->host, host_offset, output, chunk_size);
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

img_status vdi_io_write_at(img_io* io, uint64_t offset, const void* data, size_t length)
{
    vdi_file_context* context;
    const unsigned char* input;
    uint64_t remaining;
    uint64_t current_offset;

    if ((io == NULL) || (io->context == NULL) || (data == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (vdi_file_context*)io->context;
    if (context->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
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

        status = vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = vdi_host_write_at(&context->host, host_offset, input, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        input += chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

img_status vdi_io_fill_range(img_io* io, uint64_t offset, uint64_t length, uint8_t value)
{
    vdi_file_context* context;
    uint64_t remaining;
    uint64_t current_offset;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    context = (vdi_file_context*)io->context;
    if (context->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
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

        status = vdi_resolve_block_write(
            context,
            block_index,
            offset_in_block,
            &block_entry,
            &host_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)block_entry;

        status = vdi_host_fill_range(&context->host, host_offset, chunk_size, value);
        if (status != IMG_STATUS_OK) {
            return status;
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    return IMG_STATUS_OK;
}

img_status vdi_io_resize(img_io* io, uint64_t size_bytes)
{
    vdi_file_context* context;
    uint32_t new_blocks_in_image;
    uint32_t new_block_map_bytes;
    uint32_t new_block_map_padded_bytes;
    uint32_t new_offset_bmap;
    uint32_t new_offset_data;
    uint32_t new_total_block_span;
    img_status status;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (vdi_file_context*)io->context;
    if (context->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (size_bytes == context->header.disk_size) {
        io->size_bytes = size_bytes;
        return IMG_STATUS_OK;
    }

    status = vdi_calculate_layout(
        size_bytes,
        context->header.block_size,
        context->header.block_extra,
        VDI_DATA_ALIGNMENT,
        &new_blocks_in_image,
        &new_block_map_bytes,
        &new_block_map_padded_bytes,
        &new_offset_bmap,
        &new_offset_data,
        &new_total_block_span);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if ((new_offset_bmap != context->header.offset_bmap) ||
        (new_offset_data != context->header.offset_data) ||
        (new_total_block_span != context->total_block_span)) {
        return IMG_STATUS_UNSUPPORTED;
    }

    if (context->header.image_type == VDI_IMAGE_TYPE_FIXED) {
        status = vdi_resize_fixed(
            context,
            size_bytes,
            new_blocks_in_image,
            new_block_map_bytes,
            new_block_map_padded_bytes);
    } else {
        status = vdi_resize_dynamic(
            context,
            size_bytes,
            new_blocks_in_image,
            new_block_map_bytes,
            new_block_map_padded_bytes);
    }
    if (status != IMG_STATUS_OK) {
        return status;
    }
    io->size_bytes = size_bytes;
    return IMG_STATUS_OK;
}

img_status vdi_io_flush(img_io* io)
{
    vdi_file_context* context;

    if ((io == NULL) || (io->context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    context = (vdi_file_context*)io->context;
    if (context->magic != VDI_CONTEXT_MAGIC) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->recovery_required != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->read_only != 0) {
        return vdi_host_flush(&context->host);
    }
    return vdi_sync(context);
}

void vdi_io_close(img_io* io)
{
    vdi_file_context* context;

    if (io == NULL) {
        return;
    }
    if (io->context != NULL) {
        context = (vdi_file_context*)io->context;
        free(context->allocated_entries);
        free(context->block_map);
        vdi_host_close(&context->host);
        memset(context, 0, sizeof(*context));
        free(context);
    }
    memset(io, 0, sizeof(*io));
}

img_status vdi_file_get_info(img_io* io, vdi_file_info* info)
{
    vdi_file_context* context;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (info == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    vdi_fill_file_info(context, info);
    return IMG_STATUS_OK;
}

img_status vdi_file_get_uuids(img_io* io, vdi_uuid_set* uuids)
{
    vdi_file_context* context;
    img_status status;

    status = vdi_get_context(io, &context);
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

img_status vdi_file_set_uuids(img_io* io, const vdi_uuid_set* uuids)
{
    vdi_file_context* context;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (uuids == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }

    memcpy(context->header.uuid_image, uuids->image_uuid, sizeof(context->header.uuid_image));
    memcpy(context->header.uuid_last_snap, uuids->modify_uuid, sizeof(context->header.uuid_last_snap));
    memcpy(context->header.uuid_link, uuids->link_uuid, sizeof(context->header.uuid_link));
    memcpy(context->header.uuid_parent, uuids->parent_uuid, sizeof(context->header.uuid_parent));
    return vdi_sync(context);
}

img_status vdi_file_regenerate_uuids(img_io* io, uint32_t regenerate_flags)
{
    vdi_file_context* context;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (regenerate_flags == 0U) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }

    if ((regenerate_flags & VDI_UUID_REGENERATE_IMAGE) != 0U) {
        vdi_uuid_generate(context->header.uuid_image);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_MODIFY) != 0U) {
        vdi_uuid_generate(context->header.uuid_last_snap);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_LINK) != 0U) {
        vdi_uuid_generate(context->header.uuid_link);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_PARENT) != 0U) {
        vdi_uuid_generate(context->header.uuid_parent);
    }
    return vdi_sync(context);
}
