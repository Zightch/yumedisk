#include "internal.h"

#include <stdlib.h>
#include <string.h>

static void vdi_restore_map_state(
    vdi_file_context* context,
    const vdi_header* old_header,
    uint32_t* old_map,
    uint32_t old_map_bytes,
    uint32_t old_map_padded_bytes)
{
    context->header = *old_header;
    context->block_map = old_map;
    context->block_map_bytes = old_map_bytes;
    context->block_map_padded_bytes = old_map_padded_bytes;
    (void)vdi_store_block_map(context);
    (void)vdi_store_header(context);
    (void)vdi_host_flush(&context->host);
}

img_status vdi_resize_dynamic(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes)
{
    vdi_header old_header;
    uint32_t* old_map;
    uint32_t old_map_bytes;
    uint32_t old_map_padded_bytes;
    uint32_t old_blocks;
    uint64_t old_host_size;
    uint32_t* new_map;
    vdi_header new_header;
    uint64_t new_data_end;
    uint64_t max_entry_plus_one;
    uint32_t new_blocks_allocated;
    uint32_t index;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    old_header = context->header;
    old_map = context->block_map;
    old_map_bytes = context->block_map_bytes;
    old_map_padded_bytes = context->block_map_padded_bytes;
    old_blocks = context->header.blocks_in_image;
    old_host_size = context->host.size_bytes;

    new_map = (uint32_t*)calloc((size_t)new_blocks_in_image, sizeof(uint32_t));
    if (new_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    if (new_blocks_in_image > old_blocks) {
        memcpy(new_map, old_map, (size_t)old_blocks * sizeof(uint32_t));
        for (index = old_blocks; index < new_blocks_in_image; ++index) {
            new_map[index] = VDI_BLOCK_FREE;
        }
    } else if (new_blocks_in_image == old_blocks) {
        memcpy(new_map, old_map, (size_t)old_blocks * sizeof(uint32_t));
    } else {
        unsigned char* used;
        uint32_t next_slot;

        used = (unsigned char*)calloc((size_t)new_blocks_in_image, sizeof(unsigned char));
        if (used == NULL) {
            free(new_map);
            return IMG_STATUS_NO_MEMORY;
        }
        status = IMG_STATUS_OK;
        for (index = 0U; index < new_blocks_in_image; ++index) {
            uint32_t entry = old_map[index];

            new_map[index] = VDI_BLOCK_FREE;
            if (!vdi_block_is_allocated(entry)) {
                if (!vdi_block_is_free(entry) && !vdi_block_is_zero(entry)) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    break;
                }
                new_map[index] = entry;
                continue;
            }
            if (entry >= old_blocks) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            if (entry < new_blocks_in_image) {
                new_map[index] = entry;
                used[entry] = 1U;
            }
        }
        next_slot = 0U;
        for (index = 0U; (status == IMG_STATUS_OK) && (index < new_blocks_in_image); ++index) {
            uint32_t entry = old_map[index];

            if (!vdi_block_is_allocated(entry) || (entry < new_blocks_in_image)) {
                continue;
            }
            while ((next_slot < new_blocks_in_image) && (used[next_slot] != 0U)) {
                next_slot += 1U;
            }
            if (next_slot >= new_blocks_in_image) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            new_map[index] = next_slot;
            used[next_slot] = 1U;
            status = vdi_copy_host_range(
                &context->host,
                vdi_get_block_host_base(context, next_slot),
                vdi_get_block_host_base(context, entry),
                context->total_block_span);
        }
        free(used);
        if (status != IMG_STATUS_OK) {
            free(new_map);
            return status;
        }
    }

    new_blocks_allocated = 0U;
    max_entry_plus_one = 0U;
    for (index = 0U; index < new_blocks_in_image; ++index) {
        uint32_t entry = new_map[index];

        if (!vdi_block_is_allocated(entry)) {
            if (!vdi_block_is_free(entry) && !vdi_block_is_zero(entry)) {
                free(new_map);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            continue;
        }
        if (entry >= new_blocks_in_image) {
            free(new_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        new_blocks_allocated += 1U;
        if (((uint64_t)entry + 1U) > max_entry_plus_one) {
            max_entry_plus_one = (uint64_t)entry + 1U;
        }
    }
    new_data_end = (uint64_t)context->header.offset_data +
        (max_entry_plus_one * (uint64_t)context->total_block_span);

    new_header = context->header;
    new_header.disk_size = target_size_bytes;
    new_header.blocks_in_image = new_blocks_in_image;
    new_header.blocks_allocated = new_blocks_allocated;
    vdi_uuid_generate(new_header.uuid_modify);

    context->header = new_header;
    context->block_map = new_map;
    context->block_map_bytes = new_block_map_bytes;
    context->block_map_padded_bytes = new_block_map_padded_bytes;
    status = vdi_store_block_map(context);
    if (status == IMG_STATUS_OK) {
        status = vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(&context->host);
    }
    if (status != IMG_STATUS_OK) {
        vdi_restore_map_state(
            context,
            &old_header,
            old_map,
            old_map_bytes,
            old_map_padded_bytes);
        free(new_map);
        return status;
    }

    if (new_data_end < old_host_size) {
        status = vdi_host_resize(&context->host, new_data_end);
        if (status != IMG_STATUS_OK) {
            vdi_restore_map_state(
                context,
                &old_header,
                old_map,
                old_map_bytes,
                old_map_padded_bytes);
            free(new_map);
            return status;
        }
        status = vdi_host_flush(&context->host);
        if (status != IMG_STATUS_OK) {
            free(old_map);
            context->recovery_required = 1;
            (void)vdi_rebuild_allocation_state(context);
            return status;
        }
    }

    free(old_map);
    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }
    return IMG_STATUS_OK;
}

img_status vdi_resize_fixed(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes)
{
    vdi_header old_header;
    uint32_t* old_map;
    uint32_t old_map_bytes;
    uint32_t old_map_padded_bytes;
    uint32_t old_blocks;
    uint64_t old_host_size;
    uint64_t old_data_end;
    uint64_t new_data_end;
    uint32_t* new_map;
    vdi_header new_header;
    uint32_t index;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    old_header = context->header;
    old_map = context->block_map;
    old_map_bytes = context->block_map_bytes;
    old_map_padded_bytes = context->block_map_padded_bytes;
    old_blocks = context->header.blocks_in_image;
    old_host_size = context->host.size_bytes;
    old_data_end = (uint64_t)context->header.offset_data +
        ((uint64_t)old_blocks * (uint64_t)context->total_block_span);
    new_data_end = (uint64_t)context->header.offset_data +
        ((uint64_t)new_blocks_in_image * (uint64_t)context->total_block_span);

    new_map = (uint32_t*)calloc((size_t)new_blocks_in_image, sizeof(uint32_t));
    if (new_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < new_blocks_in_image; ++index) {
        new_map[index] = index;
    }

    if (new_blocks_in_image > old_blocks) {
        status = vdi_host_resize(&context->host, new_data_end);
        if (status == IMG_STATUS_OK) {
            status = vdi_host_fill_range(
                &context->host,
                old_data_end,
                new_data_end - old_data_end,
                0U);
        }
        if (status != IMG_STATUS_OK) {
            if (context->host.size_bytes > old_host_size) {
                (void)vdi_host_resize(&context->host, old_host_size);
            }
            free(new_map);
            return status;
        }
    }

    new_header = context->header;
    new_header.disk_size = target_size_bytes;
    new_header.blocks_in_image = new_blocks_in_image;
    new_header.blocks_allocated = new_blocks_in_image;
    vdi_uuid_generate(new_header.uuid_modify);

    context->header = new_header;
    context->block_map = new_map;
    context->block_map_bytes = new_block_map_bytes;
    context->block_map_padded_bytes = new_block_map_padded_bytes;
    status = vdi_store_block_map(context);
    if (status == IMG_STATUS_OK) {
        status = vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(&context->host);
    }
    if (status != IMG_STATUS_OK) {
        context->header = old_header;
        context->block_map = old_map;
        context->block_map_bytes = old_map_bytes;
        context->block_map_padded_bytes = old_map_padded_bytes;
        if (context->host.size_bytes > old_host_size) {
            (void)vdi_host_resize(&context->host, old_host_size);
        }
        (void)vdi_store_block_map(context);
        (void)vdi_store_header(context);
        (void)vdi_host_flush(&context->host);
        free(new_map);
        return status;
    }

    if (new_blocks_in_image < old_blocks) {
        status = vdi_host_resize(&context->host, new_data_end);
        if (status != IMG_STATUS_OK) {
            vdi_restore_map_state(
                context,
                &old_header,
                old_map,
                old_map_bytes,
                old_map_padded_bytes);
            free(new_map);
            return status;
        }
        status = vdi_host_flush(&context->host);
        if (status != IMG_STATUS_OK) {
            free(old_map);
            context->recovery_required = 1;
            (void)vdi_rebuild_allocation_state(context);
            return status;
        }
    }

    free(old_map);
    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }
    return IMG_STATUS_OK;
}
