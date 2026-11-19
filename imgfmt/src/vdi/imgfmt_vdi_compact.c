#include "imgfmt_vdi_internal.h"
#include "imgfmt_vdi_open.h"

#include <stdlib.h>
#include <string.h>




img_status imgfmt_vdi_file_compact(img_file* file)
{
    imgfmt_vdi_file_context* context;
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

    for (logical_block_index = 0U;
         logical_block_index < context->header.blocks_in_image;
         ++logical_block_index) {
        uint32_t block_entry = context->block_map[logical_block_index];
        int is_zero = 0;

        if (imgfmt_vdi_block_is_unallocated(block_entry)) {
            continue;
        }
        status = imgfmt_vdi_block_data_is_zero(context, block_entry, &is_zero);
        if (status != IMG_STATUS_OK) {
            free(reverse_block_map);
            return status;
        }
        if (!is_zero) {
            continue;
        }
        status = imgfmt_vdi_discard_block_with_reverse_map(
            context,
            logical_block_index,
            reverse_block_map);
        if (status != IMG_STATUS_OK) {
            free(reverse_block_map);
            return status;
        }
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
