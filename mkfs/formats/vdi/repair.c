#include "internal.h"

#include <stdlib.h>
#include <string.h>

static void vdi_fill_repair_result(
    const vdi_file_context* context,
    uint32_t applied_flags,
    vdi_repair_result* result)
{
    if ((context == NULL) || (result == NULL)) {
        return;
    }

    memset(result, 0, sizeof(*result));
    result->applied_flags = applied_flags;
    result->blocks_allocated = context->header.blocks_allocated;
    result->host_size_bytes = context->host.size_bytes;
}

img_status vdi_build_reverse_block_map(
    const vdi_file_context* context,
    uint32_t* reverse_block_map)
{
    uint32_t block_index;
    uint32_t entry;

    if ((context == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        reverse_block_map[block_index] = VDI_BLOCK_FREE;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        entry = context->block_map[block_index];
        if (!vdi_block_entry_is_valid(entry, context->header.blocks_in_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vdi_block_is_allocated(entry)) {
            continue;
        }
        if (reverse_block_map[entry] != VDI_BLOCK_FREE) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        reverse_block_map[entry] = block_index;
    }
    return IMG_STATUS_OK;
}

img_status vdi_copy_host_range(
    vdi_host* host,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length)
{
    unsigned char buffer[64U * 1024U];
    uint64_t copied;

    if (host == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }

    copied = 0U;
    while (copied < length) {
        size_t chunk_size = sizeof(buffer);
        img_status status;

        if ((uint64_t)chunk_size > (length - copied)) {
            chunk_size = (size_t)(length - copied);
        }
        status = vdi_host_read_at(host, src_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vdi_host_write_at(host, dst_offset + copied, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        copied += (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

img_status vdi_block_data_is_zero(
    const vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero)
{
    uint64_t base_offset;
    img_status status;

    if ((context == NULL) || (is_zero == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_get_block_data_offset(context, block_entry, &base_offset);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_range_is_zero(
        &context->host,
        base_offset,
        (uint64_t)context->header.block_size,
        is_zero);
}

img_status vdi_plan_init(
    vdi_file_context* context,
    vdi_transaction_plan* plan)
{
    size_t map_bytes;
    uint32_t index;

    if ((context == NULL) || (plan == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((context->block_map == NULL) || (context->header.blocks_in_image == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(plan, 0, sizeof(*plan));
    plan->blocks_in_image = context->header.blocks_in_image;
    plan->total_block_span = context->total_block_span;
    plan->target_blocks_allocated = context->header.blocks_allocated;
    if (plan->target_blocks_allocated > plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    map_bytes = (size_t)plan->blocks_in_image * sizeof(uint32_t);
    plan->target_block_map = (uint32_t*)malloc(map_bytes);
    plan->origin_entries = (uint32_t*)malloc(map_bytes);
    plan->logical_origin_entries = (uint32_t*)malloc(map_bytes);
    if ((plan->target_block_map == NULL) ||
        (plan->origin_entries == NULL) ||
        (plan->logical_origin_entries == NULL)) {
        vdi_plan_free(plan);
        return IMG_STATUS_NO_MEMORY;
    }
    memcpy(plan->target_block_map, context->block_map, map_bytes);
    for (index = 0U; index < plan->blocks_in_image; ++index) {
        plan->origin_entries[index] = index;
        plan->logical_origin_entries[index] = context->block_map[index];
    }
    return IMG_STATUS_OK;
}

void vdi_plan_free(vdi_transaction_plan* plan)
{
    if (plan == NULL) {
        return;
    }
    free(plan->target_block_map);
    free(plan->origin_entries);
    free(plan->logical_origin_entries);
    free(plan->moves);
    memset(plan, 0, sizeof(*plan));
}

static img_status vdi_grow_storage(
    void** storage,
    uint32_t* capacity,
    uint32_t count,
    uint32_t initial_capacity,
    size_t element_size)
{
    void* grown;
    uint32_t new_capacity;

    if (count == *capacity) {
        if (*capacity == 0U) {
            new_capacity = initial_capacity;
        } else {
            if (*capacity > (UINT32_MAX / 2U)) {
                return IMG_STATUS_NO_MEMORY;
            }
            new_capacity = *capacity * 2U;
        }
#if SIZE_MAX <= UINT32_MAX
        if ((size_t)new_capacity > (SIZE_MAX / element_size)) {
            return IMG_STATUS_NO_MEMORY;
        }
#endif
        grown = realloc(*storage, (size_t)new_capacity * element_size);
        if (grown == NULL) {
            return IMG_STATUS_NO_MEMORY;
        }
        *storage = grown;
        *capacity = new_capacity;
    }
    return IMG_STATUS_OK;
}

static img_status vdi_plan_add_move(
    vdi_transaction_plan* plan,
    uint32_t dst_entry,
    uint32_t src_entry,
    uint32_t src_origin_entry)
{
    img_status status;

    if (plan == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((dst_entry >= plan->blocks_in_image) ||
        (src_entry >= plan->blocks_in_image) ||
        (src_origin_entry >= plan->blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vdi_grow_storage(
        (void**)&plan->moves,
        &plan->move_capacity,
        plan->move_count,
        64U,
        sizeof(vdi_move_record));
    if (status != IMG_STATUS_OK) {
        return status;
    }

    memset(&plan->moves[plan->move_count], 0, sizeof(plan->moves[plan->move_count]));
    plan->moves[plan->move_count].dst_entry = dst_entry;
    plan->moves[plan->move_count].src_entry = src_entry;
    plan->moves[plan->move_count].src_origin_entry = src_origin_entry;
    plan->move_count += 1U;
    return IMG_STATUS_OK;
}

static img_status vdi_plan_move_entry(
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t dst_entry,
    uint32_t src_entry)
{
    uint32_t moved_logical_block;
    img_status status;

    moved_logical_block = reverse_block_map[src_entry];
    if (moved_logical_block >= plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vdi_plan_add_move(
        plan,
        dst_entry,
        src_entry,
        plan->origin_entries[src_entry]);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    plan->origin_entries[dst_entry] = plan->origin_entries[src_entry];
    plan->target_block_map[moved_logical_block] = dst_entry;
    reverse_block_map[dst_entry] = moved_logical_block;
    reverse_block_map[src_entry] = VDI_BLOCK_FREE;
    return IMG_STATUS_OK;
}

/*
 * Plan the discard of one logical block without touching the data region.
 *
 * The planner mirrors the in-place algorithm exactly, but records every
 * block copy as (destination, execution source, original content source).
 * The original content source is the entry that held this content before the
 * transaction, which flattens move chains so a replay can stage and write
 * every destination independently.
 */
static img_status vdi_plan_release_allocated_block(
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index,
    uint32_t replacement_entry)
{
    uint32_t entry;
    uint32_t last_entry;

    if (logical_block_index >= plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    entry = plan->target_block_map[logical_block_index];
    if ((plan->target_blocks_allocated == 0U) ||
        (entry >= plan->blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    last_entry = plan->blocks_in_image;
    while (last_entry > 0U) {
        last_entry -= 1U;
        if (reverse_block_map[last_entry] != VDI_BLOCK_FREE) {
            break;
        }
    }
    if ((last_entry >= plan->blocks_in_image) ||
        (reverse_block_map[last_entry] == VDI_BLOCK_FREE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (entry != last_entry) {
        img_status status;

        status = vdi_plan_move_entry(plan, reverse_block_map, entry, last_entry);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    } else {
        reverse_block_map[last_entry] = VDI_BLOCK_FREE;
    }

    plan->target_block_map[logical_block_index] = replacement_entry;
    plan->target_blocks_allocated -= 1U;
    return IMG_STATUS_OK;
}

img_status vdi_plan_discard_block(
    vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index)
{
    uint32_t entry;

    if ((context == NULL) || (plan == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (logical_block_index >= plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = plan->target_block_map[logical_block_index];
    if (!vdi_block_entry_is_valid(entry, plan->blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!vdi_block_is_allocated(entry)) {
        plan->target_block_map[logical_block_index] = VDI_BLOCK_ZERO;
        return IMG_STATUS_OK;
    }
    return vdi_plan_release_allocated_block(
        plan,
        reverse_block_map,
        logical_block_index,
        VDI_BLOCK_ZERO);
}

img_status vdi_plan_release_block(
    vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map,
    uint32_t logical_block_index,
    uint32_t replacement_entry)
{
    uint32_t entry;

    if ((context == NULL) || (plan == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((replacement_entry != VDI_BLOCK_ZERO) &&
        (replacement_entry != VDI_BLOCK_FREE)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (logical_block_index >= plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    entry = plan->target_block_map[logical_block_index];
    if (!vdi_block_entry_is_valid(entry, plan->blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (!vdi_block_is_allocated(entry)) {
        return IMG_STATUS_OK;
    }
    return vdi_plan_release_allocated_block(
        plan,
        reverse_block_map,
        logical_block_index,
        replacement_entry);
}

img_status vdi_plan_pack_allocated_entries(
    vdi_file_context* context,
    vdi_transaction_plan* plan,
    uint32_t* reverse_block_map)
{
    uint32_t hole_index;
    uint32_t highest_used_plus_one;

    if ((context == NULL) || (plan == NULL) || (reverse_block_map == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    highest_used_plus_one = plan->blocks_in_image;
    while (highest_used_plus_one > 0U) {
        if (reverse_block_map[highest_used_plus_one - 1U] != VDI_BLOCK_FREE) {
            break;
        }
        highest_used_plus_one -= 1U;
    }

    for (hole_index = 0U;
         (hole_index < plan->target_blocks_allocated) &&
         (hole_index < highest_used_plus_one);
         ++hole_index) {
        img_status status;
        uint32_t source_entry;

        if (reverse_block_map[hole_index] != VDI_BLOCK_FREE) {
            continue;
        }
        while (highest_used_plus_one > 0U) {
            if (reverse_block_map[highest_used_plus_one - 1U] != VDI_BLOCK_FREE) {
                break;
            }
            highest_used_plus_one -= 1U;
        }
        if ((highest_used_plus_one == 0U) ||
            ((highest_used_plus_one - 1U) <= hole_index)) {
            break;
        }

        source_entry = highest_used_plus_one - 1U;
        status = vdi_plan_move_entry(
            plan,
            reverse_block_map,
            hole_index,
            source_entry);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }

    return IMG_STATUS_OK;
}

img_status vdi_context_check_repair(
    vdi_file_context* context,
    uint32_t repair_flags,
    int apply,
    uint32_t* repair_needed_out,
    vdi_repair_result* result)
{
    uint32_t applied_flags = 0U;
    uint32_t* reverse_block_map = NULL;
    uint32_t actual_allocated = 0U;
    uint32_t block_index;
    img_status status;

    if (context == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (repair_needed_out != NULL) {
        *repair_needed_out = 0U;
    }
    if ((apply != 0) && (context->read_only != 0)) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((context->block_map == NULL) ||
        (context->header.blocks_in_image == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    reverse_block_map = (uint32_t*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(uint32_t));
    if (reverse_block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    if (context->header.image_type == VDI_IMAGE_TYPE_FIXED) {
        for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
            if (context->block_map[block_index] != block_index) {
                if ((repair_flags & VDI_REPAIR_FIXED_BLOCK_MAP) == 0U) {
                    status = IMG_STATUS_LAYOUT_ERROR;
                    goto cleanup;
                }
                context->block_map[block_index] = block_index;
                applied_flags |= VDI_REPAIR_FIXED_BLOCK_MAP;
            }
        }
    }

    status = vdi_build_reverse_block_map(context, reverse_block_map);
    if (status != IMG_STATUS_OK) {
        goto cleanup;
    }
    for (block_index = 0U; block_index < context->header.blocks_in_image; ++block_index) {
        if (reverse_block_map[block_index] != VDI_BLOCK_FREE) {
            actual_allocated += 1U;
        }
    }
    if (actual_allocated != context->header.blocks_allocated) {
        if ((repair_flags & VDI_REPAIR_BLOCKS_ALLOCATED) == 0U) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        applied_flags |= VDI_REPAIR_BLOCKS_ALLOCATED;
    }

    if (vdi_uuid_is_zero(context->header.uuid_create)) {
        if ((repair_flags & VDI_REPAIR_IMAGE_UUID_IF_ZERO) == 0U) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        applied_flags |= VDI_REPAIR_IMAGE_UUID_IF_ZERO;
    }
    if (vdi_uuid_is_zero(context->header.uuid_modify)) {
        if ((repair_flags & VDI_REPAIR_MODIFY_UUID_IF_ZERO) == 0U) {
            status = IMG_STATUS_LAYOUT_ERROR;
            goto cleanup;
        }
        applied_flags |= VDI_REPAIR_MODIFY_UUID_IF_ZERO;
    }
    if (context->header.image_type != VDI_IMAGE_TYPE_DIFF) {
        /* A diff image keeps its parent linkage; only a base image may clear
         * stale linkage fields. */
        if ((!vdi_uuid_is_zero(context->header.uuid_linkage)) ||
            (!vdi_uuid_is_zero(context->header.uuid_parent_modify))) {
            if ((repair_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) == 0U) {
                status = IMG_STATUS_LAYOUT_ERROR;
                goto cleanup;
            }
            applied_flags |= VDI_REPAIR_CLEAR_BASE_LINKAGE;
        }
    }
    status = IMG_STATUS_OK;

cleanup:
    free(reverse_block_map);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (repair_needed_out != NULL) {
        *repair_needed_out = applied_flags;
    }
    if ((apply == 0) || (applied_flags == 0U)) {
        status = vdi_rebuild_allocation_state(context);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        vdi_fill_repair_result(context, 0U, result);
        return IMG_STATUS_OK;
    }

    if ((applied_flags & VDI_REPAIR_BLOCKS_ALLOCATED) != 0U) {
        context->header.blocks_allocated = actual_allocated;
    }
    if ((applied_flags & VDI_REPAIR_IMAGE_UUID_IF_ZERO) != 0U) {
        vdi_uuid_generate(context->header.uuid_create);
    }
    if ((applied_flags & VDI_REPAIR_MODIFY_UUID_IF_ZERO) != 0U) {
        vdi_uuid_generate(context->header.uuid_modify);
    }
    if ((applied_flags & VDI_REPAIR_CLEAR_BASE_LINKAGE) != 0U) {
        vdi_zero_uuid(context->header.uuid_linkage);
        vdi_zero_uuid(context->header.uuid_parent_modify);
    }
    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    vdi_mark_modified(context);
    status = vdi_sync(context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    vdi_fill_repair_result(context, applied_flags, result);
    return IMG_STATUS_OK;
}

img_status vdi_file_check_and_repair(
    img_instance* io,
    uint32_t repair_flags,
    vdi_repair_result* result)
{
    vdi_file_context* context;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    return vdi_context_check_repair(context, repair_flags, 1, NULL, result);
}

typedef struct vdi_fill_op {
    uint32_t block_index;
    uint32_t offset_in_block;
    uint32_t length;
} vdi_fill_op;

static img_status vdi_push_fill_op(
    vdi_fill_op** ops,
    uint32_t* count,
    uint32_t* capacity,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t length)
{
    img_status status;

    if ((ops == NULL) || (count == NULL) || (capacity == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_grow_storage(
        (void**)ops,
        capacity,
        *count,
        16U,
        sizeof(vdi_fill_op));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    (*ops)[*count].block_index = block_index;
    (*ops)[*count].offset_in_block = offset_in_block;
    (*ops)[*count].length = length;
    *count += 1U;
    return IMG_STATUS_OK;
}

static img_status vdi_apply_fill_ops(
    vdi_file_context* context,
    const vdi_transaction_plan* plan,
    const vdi_fill_op* ops,
    uint32_t count)
{
    uint32_t index;

    if ((context == NULL) || (plan == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0U; index < count; ++index) {
        uint32_t entry;
        uint64_t data_offset;
        img_status status;

        if (ops[index].block_index >= plan->blocks_in_image) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        entry = plan->target_block_map[ops[index].block_index];
        if (!vdi_block_entry_is_valid(entry, plan->blocks_in_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (!vdi_block_is_allocated(entry)) {
            /* The block no longer maps to data; reads return zeros. */
            continue;
        }
        status = vdi_get_block_data_offset(context, entry, &data_offset);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        status = vdi_host_fill_range(
            &context->host,
            data_offset + (uint64_t)ops[index].offset_in_block,
            (uint64_t)ops[index].length,
            0U);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return IMG_STATUS_OK;
}

/*
 * A partial discard inside a diff image's FREE block must stop parent
 * fallback for that range.  Copy the parent block up front (the same
 * copy-on-write path a partial write uses) and persist the new map before
 * the journaled transaction plans the remaining blocks.
 */
static img_status vdi_discard_diff_blocks(
    vdi_file_context* context,
    uint64_t offset,
    uint64_t length)
{
    int cow_written = 0;
    uint64_t remaining = length;
    uint64_t current_offset = offset;
    img_status status = IMG_STATUS_OK;

    while ((remaining > 0U) && (status == IMG_STATUS_OK)) {
        uint32_t block_index =
            (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        uint32_t offset_in_block =
            (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        uint32_t chunk_size = context->header.block_size - offset_in_block;
        uint32_t entry;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }
        if (block_index >= context->header.blocks_in_image) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        entry = context->block_map[block_index];
        if (!vdi_block_entry_is_valid(entry, context->header.blocks_in_image)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        if (vdi_block_is_free(entry) &&
            !((offset_in_block == 0U) &&
              (chunk_size == context->header.block_size))) {
            status = vdi_context_fill_block(
                context,
                block_index,
                offset_in_block,
                chunk_size,
                0U);
            if (status == IMG_STATUS_OK) {
                cow_written = 1;
            }
        }
        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }
    if (status != IMG_STATUS_OK) {
        if (cow_written != 0) {
            img_status sync_status = vdi_sync(context);
            if (sync_status != IMG_STATUS_OK) {
                context->recovery_required = 1;
            }
        }
        return status;
    }
    if (cow_written != 0) {
        status = vdi_sync(context);
        if (status != IMG_STATUS_OK) {
            context->recovery_required = 1;
            return status;
        }
    }
    return IMG_STATUS_OK;
}

img_status vdi_file_discard_range(img_instance* io, uint64_t offset, uint64_t length)
{
    vdi_file_context* context;
    vdi_transaction_plan plan;
    vdi_fill_op* fill_ops = NULL;
    uint32_t fill_count = 0U;
    uint32_t fill_capacity = 0U;
    uint32_t* reverse_block_map = NULL;
    uint64_t remaining;
    uint64_t current_offset;
    img_status status;

    status = vdi_get_context(io, &context);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if (context->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (context->header.image_type != VDI_IMAGE_TYPE_NORMAL &&
        context->header.image_type != VDI_IMAGE_TYPE_DIFF) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if ((offset >= io->io.size_bytes) || (length > (io->io.size_bytes - offset))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    if (context->header.image_type == VDI_IMAGE_TYPE_DIFF) {
        status = vdi_discard_diff_blocks(context, offset, length);
        if (status != IMG_STATUS_OK) {
            return status;
        }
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

    /* Plan only: no byte of the data region is written before the journal is
     * durable.  Partial-block discards are recorded and applied after the
     * planned moves so they target the final block locations. */
    remaining = length;
    current_offset = offset;
    while ((remaining > 0U) && (status == IMG_STATUS_OK)) {
        uint32_t block_index =
            (uint32_t)(current_offset / (uint64_t)context->header.block_size);
        uint32_t offset_in_block =
            (uint32_t)(current_offset % (uint64_t)context->header.block_size);
        uint32_t chunk_size = context->header.block_size - offset_in_block;
        uint32_t block_entry;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (uint32_t)remaining;
        }
        if (block_index >= plan.blocks_in_image) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        block_entry = plan.target_block_map[block_index];

        if ((offset_in_block == 0U) && (chunk_size == context->header.block_size)) {
            status = vdi_plan_discard_block(
                context,
                &plan,
                reverse_block_map,
                block_index);
        } else if (vdi_block_is_allocated(block_entry)) {
            status = vdi_push_fill_op(
                &fill_ops,
                &fill_count,
                &fill_capacity,
                block_index,
                offset_in_block,
                chunk_size);
        }

        current_offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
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
        status = vdi_transaction_execute(context, &plan);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_apply_fill_ops(context, &plan, fill_ops, fill_count);
        if ((status != IMG_STATUS_OK) && (plan.journal_written != 0)) {
            /* The journal stays on disk; reopening the image replays it. */
            context->recovery_required = 1;
        }
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_transaction_commit(context, &plan);
    }

    free(fill_ops);
    vdi_plan_free(&plan);
    return status;
}

