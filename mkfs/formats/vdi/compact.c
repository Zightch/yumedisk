#include "internal.h"

#include <stdlib.h>
#include <string.h>

static img_status vdi_block_equals_parent(
    const vdi_file_context* context,
    uint32_t origin_entry,
    uint32_t logical_block_index,
    int* equal)
{
    unsigned char child_buffer[64U * 1024U];
    unsigned char parent_buffer[64U * 1024U];
    uint64_t child_base;
    uint32_t offset;

    if ((context == NULL) || (equal == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *equal = 0;
    if (context->parent == NULL) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    child_base = vdi_get_block_host_base(context, origin_entry) +
                 (uint64_t)context->header.block_extra;
    offset = 0U;
    while (offset < context->header.block_size) {
        uint32_t chunk_size = (uint32_t)sizeof(child_buffer);
        img_status status;

        if (chunk_size > (context->header.block_size - offset)) {
            chunk_size = context->header.block_size - offset;
        }
        status = vdi_host_read_at(
            &context->host,
            child_base + (uint64_t)offset,
            child_buffer,
            chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vdi_context_read_block(
            context->parent,
            logical_block_index,
            offset,
            parent_buffer,
            chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(child_buffer, parent_buffer, chunk_size) != 0) {
            return IMG_STATUS_OK;
        }
        offset += chunk_size;
    }
    *equal = 1;
    return IMG_STATUS_OK;
}

img_status vdi_file_compact(img_io* io)
{
    vdi_file_context* context;
    vdi_transaction_plan plan;
    uint32_t* reverse_block_map = NULL;
    uint32_t logical_block_index;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((context->header.image_type != VDI_IMAGE_TYPE_NORMAL) &&
        (context->header.image_type != VDI_IMAGE_TYPE_DIFF)) {
        return IMG_STATUS_UNSUPPORTED;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }
    status = vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }
    status = vdi_plan_init(context, &plan);
    if (status != IMG_STATUS_OK) {
        free(reverse_block_map);
        return status;
    }

    /*
     * Plan only: the data region is not touched until the journal that
     * describes every move is durable.  When this loop finishes the target
     * block map is complete and no on-disk state has changed.
     */
    for (logical_block_index = 0U;
         (logical_block_index < plan.blocks_in_image) &&
         (status == IMG_STATUS_OK);
         ++logical_block_index) {
        uint32_t block_entry = plan.target_block_map[logical_block_index];
        int is_zero = 0;

        if (!vdi_block_is_allocated(block_entry)) {
            if (!vdi_block_is_free(block_entry) &&
                !vdi_block_is_zero(block_entry)) {
                status = IMG_STATUS_LAYOUT_ERROR;
                break;
            }
            continue;
        }
        /*
         * Reads must use the pre-transaction location: planned moves have not
         * been executed yet, so the target entry may still hold the content
         * of a discarded block.
         */
        block_entry = plan.logical_origin_entries[logical_block_index];
        if (block_entry >= plan.blocks_in_image) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        status = vdi_block_data_is_zero(context, block_entry, &is_zero);
        if (status != IMG_STATUS_OK) {
            break;
        }
        if (is_zero) {
            status = vdi_plan_discard_block(
                context,
                &plan,
                reverse_block_map,
                logical_block_index);
            continue;
        }
        if (context->header.image_type == VDI_IMAGE_TYPE_DIFF) {
            int equal_parent = 0;

            status = vdi_block_equals_parent(
                context,
                block_entry,
                logical_block_index,
                &equal_parent);
            if (status != IMG_STATUS_OK) {
                break;
            }
            if (equal_parent != 0) {
                status = vdi_plan_release_block(
                    context,
                    &plan,
                    reverse_block_map,
                    logical_block_index,
                    VDI_BLOCK_FREE);
            }
        }
    }

    if (status == IMG_STATUS_OK) {
        status = vdi_plan_pack_allocated_entries(
            context,
            &plan,
            reverse_block_map);
    }
    free(reverse_block_map);
    reverse_block_map = NULL;

    if (status == IMG_STATUS_OK) {
        vdi_uuid_generate(plan.target_uuid_modify);
        status = vdi_transaction_begin(context, &plan);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_transaction_apply_moves(context, &plan);
    }
    if (status != IMG_STATUS_OK) {
        if (plan.journal_written != 0) {
            /* The journal stays on disk; reopening the image replays it. */
            context->recovery_required = 1;
        }
    } else {
        status = vdi_transaction_commit(context, &plan);
    }

    vdi_plan_free(&plan);
    return status;
}
