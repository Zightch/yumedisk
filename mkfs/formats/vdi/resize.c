#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct vdi_resize_snapshot {
    vdi_header header;
    uint32_t* block_map;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint64_t host_size;
} vdi_resize_snapshot;

static void vdi_resize_snapshot_capture(
    const vdi_file_context* context,
    vdi_resize_snapshot* snapshot)
{
    snapshot->header = context->header;
    snapshot->block_map = context->block_map;
    snapshot->block_map_bytes = context->block_map_bytes;
    snapshot->block_map_padded_bytes = context->block_map_padded_bytes;
    snapshot->host_size = context->host.size_bytes;
}

static void vdi_resize_restore(
    vdi_file_context* context,
    const vdi_resize_snapshot* snapshot)
{
    context->header = snapshot->header;
    context->block_map = snapshot->block_map;
    context->block_map_bytes = snapshot->block_map_bytes;
    context->block_map_padded_bytes = snapshot->block_map_padded_bytes;
    if (context->host.size_bytes > snapshot->host_size) {
        (void)vdi_host_resize(&context->host, snapshot->host_size);
    }
    (void)vdi_store_block_map(context);
    (void)vdi_store_header(context);
    (void)vdi_host_flush(&context->host);
}

static img_status vdi_resize_commit(
    vdi_file_context* context,
    vdi_resize_snapshot* snapshot,
    int shrink_host,
    uint64_t new_data_end)
{
    uint32_t* new_map = context->block_map;
    img_status status;

    status = vdi_store_block_map(context);
    if (status == IMG_STATUS_OK) {
        status = vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(&context->host);
    }
    if (status != IMG_STATUS_OK) {
        goto restore;
    }

    if (shrink_host != 0) {
        status = vdi_host_resize(&context->host, new_data_end);
        if (status != IMG_STATUS_OK) {
            goto restore;
        }
        status = vdi_host_flush(&context->host);
        if (status != IMG_STATUS_OK) {
            free(snapshot->block_map);
            context->recovery_required = 1;
            (void)vdi_rebuild_allocation_state(context);
            return status;
        }
    }

    free(snapshot->block_map);
    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
    }
    return status;

restore:
    vdi_resize_restore(context, snapshot);
    free(new_map);
    return status;
}

img_status vdi_resize_dynamic(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes)
{
    vdi_resize_snapshot old;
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
    vdi_resize_snapshot_capture(context, &old);

    new_map = (uint32_t*)calloc((size_t)new_blocks_in_image, sizeof(uint32_t));
    if (new_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    if (new_blocks_in_image > old.header.blocks_in_image) {
        memcpy(new_map, old.block_map, (size_t)old.header.blocks_in_image * sizeof(uint32_t));
        for (index = old.header.blocks_in_image; index < new_blocks_in_image; ++index) {
            new_map[index] = VDI_BLOCK_FREE;
        }
    } else if (new_blocks_in_image == old.header.blocks_in_image) {
        memcpy(new_map, old.block_map, (size_t)old.header.blocks_in_image * sizeof(uint32_t));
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
            uint32_t entry = old.block_map[index];

            new_map[index] = VDI_BLOCK_FREE;
            if (!vdi_block_entry_is_valid(entry, old.header.blocks_in_image)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            if (!vdi_block_is_allocated(entry)) {
                new_map[index] = entry;
                continue;
            }
            if (entry < new_blocks_in_image) {
                new_map[index] = entry;
                used[entry] = 1U;
            }
        }
        next_slot = 0U;
        for (index = 0U; (status == IMG_STATUS_OK) && (index < new_blocks_in_image); ++index) {
            uint32_t entry = old.block_map[index];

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

        if (!vdi_block_entry_is_valid(entry, new_blocks_in_image)) {
            free(new_map);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vdi_block_is_allocated(entry)) {
            continue;
        }
        new_blocks_allocated += 1U;
        if (((uint64_t)entry + 1U) > max_entry_plus_one) {
            max_entry_plus_one = (uint64_t)entry + 1U;
        }
    }
    new_data_end = (uint64_t)context->header.offset_data +
        (max_entry_plus_one * (uint64_t)context->total_block_span);

    new_header = old.header;
    new_header.disk_size = target_size_bytes;
    new_header.blocks_in_image = new_blocks_in_image;
    new_header.blocks_allocated = new_blocks_allocated;
    vdi_uuid_generate(new_header.uuid_modify);

    context->header = new_header;
    context->block_map = new_map;
    context->block_map_bytes = new_block_map_bytes;
    context->block_map_padded_bytes = new_block_map_padded_bytes;
    return vdi_resize_commit(
        context,
        &old,
        new_data_end < old.host_size,
        new_data_end);
}

img_status vdi_resize_fixed(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes)
{
    vdi_resize_snapshot old;
    uint64_t old_data_end;
    uint64_t new_data_end;
    uint32_t* new_map;
    vdi_header new_header;
    uint32_t index;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    vdi_resize_snapshot_capture(context, &old);
    old_data_end = (uint64_t)old.header.offset_data +
        ((uint64_t)old.header.blocks_in_image * (uint64_t)context->total_block_span);
    new_data_end = (uint64_t)old.header.offset_data +
        ((uint64_t)new_blocks_in_image * (uint64_t)context->total_block_span);

    new_map = (uint32_t*)calloc((size_t)new_blocks_in_image, sizeof(uint32_t));
    if (new_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    for (index = 0U; index < new_blocks_in_image; ++index) {
        new_map[index] = index;
    }

    if (new_blocks_in_image > old.header.blocks_in_image) {
        status = vdi_host_resize(&context->host, new_data_end);
        if (status == IMG_STATUS_OK) {
            status = vdi_host_fill_range(
                &context->host,
                old_data_end,
                new_data_end - old_data_end,
                0U);
        }
        if (status != IMG_STATUS_OK) {
            if (context->host.size_bytes > old.host_size) {
                (void)vdi_host_resize(&context->host, old.host_size);
            }
            free(new_map);
            return status;
        }
    }

    new_header = old.header;
    new_header.disk_size = target_size_bytes;
    new_header.blocks_in_image = new_blocks_in_image;
    new_header.blocks_allocated = new_blocks_in_image;
    vdi_uuid_generate(new_header.uuid_modify);

    context->header = new_header;
    context->block_map = new_map;
    context->block_map_bytes = new_block_map_bytes;
    context->block_map_padded_bytes = new_block_map_padded_bytes;
    return vdi_resize_commit(
        context,
        &old,
        new_data_end < old.host_size,
        new_data_end);
}
