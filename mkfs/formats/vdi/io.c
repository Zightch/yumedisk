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

void vdi_context_free(vdi_file_context* context)
{
    if (context == NULL) {
        return;
    }
    if (context->parent != NULL) {
        vdi_context_free(context->parent);
        context->parent = NULL;
    }
    free(context->allocated_entries);
    free(context->block_map);
    vdi_host_close(&context->host);
    memset(context, 0, sizeof(*context));
    free(context);
}

static int vdi_bytes_all_zero(const void* data, uint32_t length)
{
    const unsigned char* bytes = (const unsigned char*)data;
    uint32_t index;

    for (index = 0U; index < length; ++index) {
        if (bytes[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

img_status vdi_context_read_block(
    const vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    void* data,
    uint32_t length)
{
    uint32_t entry;
    uint64_t host_offset;

    if ((context == NULL) || (data == NULL) ||
        (block_index >= context->header.blocks_in_image) ||
        ((uint64_t)offset_in_block + (uint64_t)length > (uint64_t)context->header.block_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    entry = context->block_map[block_index];
    if (vdi_block_is_allocated(entry)) {
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        host_offset = vdi_get_block_host_base(context, entry) +
                      (uint64_t)context->header.block_extra +
                      (uint64_t)offset_in_block;
        return vdi_host_read_at(&context->host, host_offset, data, length);
    }
    if (vdi_block_is_zero(entry)) {
        memset(data, 0, length);
        return IMG_STATUS_OK;
    }
    if (vdi_block_is_free(entry)) {
        if (context->parent != NULL) {
            return vdi_context_read_block(
                context->parent,
                block_index,
                offset_in_block,
                data,
                length);
        }
        if (context->header.image_type == VDI_IMAGE_TYPE_DIFF) {
            return IMG_STATUS_NOT_FOUND;
        }
        memset(data, 0, length);
        return IMG_STATUS_OK;
    }
    return IMG_STATUS_LAYOUT_ERROR;
}

static img_status vdi_copy_parent_block(
    vdi_file_context* context,
    uint32_t block_index,
    uint32_t entry)
{
    unsigned char buffer[64U * 1024U];
    uint64_t dst_base;
    uint32_t offset;

    if (context->parent == NULL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    dst_base = vdi_get_block_host_base(context, entry) +
               (uint64_t)context->header.block_extra;
    offset = 0U;
    while (offset < context->header.block_size) {
        uint32_t chunk_size = (uint32_t)sizeof(buffer);
        img_status status;

        if (chunk_size > (context->header.block_size - offset)) {
            chunk_size = context->header.block_size - offset;
        }
        status = vdi_context_read_block(
            context->parent,
            block_index,
            offset,
            buffer,
            chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vdi_host_write_at(
            &context->host,
            dst_base + (uint64_t)offset,
            buffer,
            chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        offset += chunk_size;
    }
    return IMG_STATUS_OK;
}

static img_status vdi_prepare_new_block(
    vdi_file_context* context,
    uint32_t block_index,
    int copy_parent,
    uint32_t* entry_out,
    uint64_t* data_offset_out)
{
    uint32_t entry;
    uint64_t block_base;
    uint64_t required_size;
    uint64_t old_host_size;
    img_status status;

    if ((context == NULL) || (entry_out == NULL) || (data_offset_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->header.image_type == VDI_IMAGE_TYPE_FIXED) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (context->header.blocks_allocated >= context->header.blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    entry = context->next_block_entry;
    if ((entry >= context->header.blocks_in_image) ||
        (context->allocated_entries == NULL) ||
        (context->allocated_entries[entry] != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    block_base = vdi_get_block_host_base(context, entry);
    required_size = block_base + (uint64_t)context->total_block_span;
    old_host_size = context->host.size_bytes;
    if (required_size > context->host.size_bytes) {
        status = vdi_host_resize(&context->host, required_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    if (context->header.block_extra != 0U) {
        status = vdi_host_fill_range(
            &context->host,
            block_base,
            context->header.block_extra,
            0U);
        if (status != IMG_STATUS_OK) {
            if (context->host.size_bytes > old_host_size) {
                (void)vdi_host_resize(&context->host, old_host_size);
            }
            return status;
        }
    }
    status = vdi_host_fill_range(
        &context->host,
        block_base + (uint64_t)context->header.block_extra,
        context->header.block_size,
        0U);
    if (status != IMG_STATUS_OK) {
        if (context->host.size_bytes > old_host_size) {
            (void)vdi_host_resize(&context->host, old_host_size);
        }
        return status;
    }
    if (copy_parent != 0) {
        status = vdi_copy_parent_block(context, block_index, entry);
        if (status != IMG_STATUS_OK) {
            if (context->host.size_bytes > old_host_size) {
                (void)vdi_host_resize(&context->host, old_host_size);
            }
            return status;
        }
    }

    context->block_map[block_index] = entry;
    context->allocated_entries[entry] = 1U;
    context->header.blocks_allocated += 1U;
    context->next_block_entry = entry + 1U;
    while ((context->next_block_entry < context->header.blocks_in_image) &&
           (context->allocated_entries[context->next_block_entry] != 0U)) {
        context->next_block_entry += 1U;
    }
    *entry_out = entry;
    *data_offset_out = block_base + (uint64_t)context->header.block_extra;
    return IMG_STATUS_OK;
}

img_status vdi_context_write_block(
    vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    const void* data,
    uint32_t length)
{
    uint32_t entry;
    uint32_t new_entry;
    uint64_t data_offset;
    int full_block;
    int input_zero;
    img_status status;

    if ((context == NULL) || (data == NULL) ||
        (block_index >= context->header.blocks_in_image) ||
        ((uint64_t)offset_in_block + (uint64_t)length > (uint64_t)context->header.block_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }

    entry = context->block_map[block_index];
    if (vdi_block_is_allocated(entry)) {
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        data_offset = vdi_get_block_host_base(context, entry) +
                      (uint64_t)context->header.block_extra +
                      (uint64_t)offset_in_block;
        return vdi_host_write_at(&context->host, data_offset, data, length);
    }
    if (!vdi_block_is_free(entry) && !vdi_block_is_zero(entry)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    full_block = (offset_in_block == 0U) &&
                 (length == context->header.block_size);
    input_zero = vdi_bytes_all_zero(data, length);
    if (full_block && input_zero) {
        context->block_map[block_index] = VDI_BLOCK_ZERO;
        return IMG_STATUS_OK;
    }
    if (full_block) {
        status = vdi_prepare_new_block(
            context,
            block_index,
            0,
            &new_entry,
            &data_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)new_entry;
        return vdi_host_write_at(
            &context->host,
            data_offset,
            data,
            length);
    }

    if (input_zero) {
        if (vdi_block_is_zero(entry)) {
            return IMG_STATUS_OK;
        }
        if (vdi_block_is_free(entry) &&
            (context->header.image_type != VDI_IMAGE_TYPE_DIFF)) {
            return IMG_STATUS_OK;
        }
    }
    status = vdi_prepare_new_block(
        context,
        block_index,
        (context->header.image_type == VDI_IMAGE_TYPE_DIFF) &&
            vdi_block_is_free(entry),
        &new_entry,
        &data_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    (void)new_entry;
    return vdi_host_write_at(
        &context->host,
        data_offset + (uint64_t)offset_in_block,
        data,
        length);
}

img_status vdi_context_fill_block(
    vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t length,
    uint8_t value)
{
    uint32_t entry;
    uint32_t new_entry;
    uint64_t data_offset;
    int full_block;
    img_status status;

    if ((context == NULL) ||
        (block_index >= context->header.blocks_in_image) ||
        ((uint64_t)offset_in_block + (uint64_t)length > (uint64_t)context->header.block_size)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }

    entry = context->block_map[block_index];
    if (vdi_block_is_allocated(entry)) {
        if (entry >= context->header.blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        data_offset = vdi_get_block_host_base(context, entry) +
                      (uint64_t)context->header.block_extra +
                      (uint64_t)offset_in_block;
        return vdi_host_fill_range(&context->host, data_offset, length, value);
    }
    if (!vdi_block_is_free(entry) && !vdi_block_is_zero(entry)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    full_block = (offset_in_block == 0U) &&
                 (length == context->header.block_size);
    if (full_block && (value == 0U)) {
        context->block_map[block_index] = VDI_BLOCK_ZERO;
        return IMG_STATUS_OK;
    }
    if (full_block) {
        status = vdi_prepare_new_block(
            context,
            block_index,
            0,
            &new_entry,
            &data_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        (void)new_entry;
        return vdi_host_fill_range(
            &context->host,
            data_offset,
            length,
            value);
    }

    if (value == 0U) {
        if (vdi_block_is_zero(entry)) {
            return IMG_STATUS_OK;
        }
        if (vdi_block_is_free(entry) &&
            (context->header.image_type != VDI_IMAGE_TYPE_DIFF)) {
            return IMG_STATUS_OK;
        }
    }
    status = vdi_prepare_new_block(
        context,
        block_index,
        (context->header.image_type == VDI_IMAGE_TYPE_DIFF) &&
            vdi_block_is_free(entry),
        &new_entry,
        &data_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    (void)new_entry;
    return vdi_host_fill_range(
        &context->host,
        data_offset + (uint64_t)offset_in_block,
        length,
        value);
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
        uint32_t chunk_size;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = vdi_context_read_block(
            context,
            block_index,
            offset_in_block,
            output,
            chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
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
        uint32_t chunk_size;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = vdi_context_write_block(
            context,
            block_index,
            offset_in_block,
            input,
            chunk_size);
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
        uint32_t chunk_size;
        img_status status;

        block_index = (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        offset_in_block = (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        chunk_size = context->header.block_size - offset_in_block;
        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }

        status = vdi_context_fill_block(
            context,
            block_index,
            offset_in_block,
            chunk_size,
            value);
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
    if (context->header.image_type == VDI_IMAGE_TYPE_DIFF) {
        /* The parent chain is read-only and must keep the same capacity. */
        return IMG_STATUS_UNSUPPORTED;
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
    } else if (context->header.image_type == VDI_IMAGE_TYPE_NORMAL) {
        status = vdi_resize_dynamic(
            context,
            size_bytes,
            new_blocks_in_image,
            new_block_map_bytes,
            new_block_map_padded_bytes);
    } else {
        return IMG_STATUS_UNSUPPORTED;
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
    if (io == NULL) {
        return;
    }
    if (io->context != NULL) {
        vdi_context_free((vdi_file_context*)io->context);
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

    memcpy(uuids->create_uuid, context->header.uuid_create, sizeof(uuids->create_uuid));
    memcpy(uuids->modify_uuid, context->header.uuid_modify, sizeof(uuids->modify_uuid));
    memcpy(uuids->linkage_uuid, context->header.uuid_linkage, sizeof(uuids->linkage_uuid));
    memcpy(uuids->parent_modify_uuid, context->header.uuid_parent_modify, sizeof(uuids->parent_modify_uuid));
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

    memcpy(context->header.uuid_create, uuids->create_uuid, sizeof(context->header.uuid_create));
    memcpy(context->header.uuid_modify, uuids->modify_uuid, sizeof(context->header.uuid_modify));
    memcpy(context->header.uuid_linkage, uuids->linkage_uuid, sizeof(context->header.uuid_linkage));
    memcpy(context->header.uuid_parent_modify, uuids->parent_modify_uuid, sizeof(context->header.uuid_parent_modify));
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

    if ((regenerate_flags & VDI_UUID_REGENERATE_CREATE) != 0U) {
        vdi_uuid_generate(context->header.uuid_create);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_MODIFY) != 0U) {
        vdi_uuid_generate(context->header.uuid_modify);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_LINKAGE) != 0U) {
        vdi_uuid_generate(context->header.uuid_linkage);
    }
    if ((regenerate_flags & VDI_UUID_REGENERATE_PARENT_MODIFY) != 0U) {
        vdi_uuid_generate(context->header.uuid_parent_modify);
    }
    return vdi_sync(context);
}
