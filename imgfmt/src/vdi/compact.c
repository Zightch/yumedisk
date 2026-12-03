#include "internal.h"

#include <stdlib.h>

img_status imgfmt_vdi_file_compact(img_file* file)
{
    imgfmt_vdi_file_context* context;
    imgfmt_vdi_transaction_plan plan;
    uint32_t* reverse_block_map = NULL;
    uint32_t logical_block_index;
    img_status status;

    status = imgfmt_vdi_get_context(file, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        return IMG_STATUS_UNSUPPORTED;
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
    status = imgfmt_vdi_plan_init(context, &plan);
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

        if (imgfmt_vdi_block_is_unallocated(block_entry)) {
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
        status = imgfmt_vdi_block_data_is_zero(context, block_entry, &is_zero);
        if (status != IMG_STATUS_OK) {
            break;
        }
        if (!is_zero) {
            continue;
        }
        status = imgfmt_vdi_plan_discard_block(
            context,
            &plan,
            reverse_block_map,
            logical_block_index);
    }

    if (status == IMG_STATUS_OK) {
        status = imgfmt_vdi_plan_pack_allocated_entries(
            context,
            &plan,
            reverse_block_map);
    }
    free(reverse_block_map);
    reverse_block_map = NULL;

    if (status == IMG_STATUS_OK) {
        imgfmt_vdi_uuid_generate(plan.target_uuid_last_snap);
        status = imgfmt_vdi_transaction_begin(context, &plan);
    }
    if (status == IMG_STATUS_OK) {
        status = imgfmt_vdi_transaction_apply_moves(context, &plan);
    }
    if (status != IMG_STATUS_OK) {
        if (plan.journal_written != 0) {
            /* The journal stays on disk; reopening the image replays it. */
            context->recovery_required = 1;
        }
    } else {
        status = imgfmt_vdi_transaction_commit(context, &plan);
    }

    imgfmt_vdi_plan_free(&plan);
    return status;
}
