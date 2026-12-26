#include "private.h"

static img_status vdi_journal_write_marker(
    vdi_host* host,
    uint64_t marker_offset,
    const unsigned char magic[8],
    uint64_t journal_start,
    uint64_t total_length)
{
    unsigned char raw_marker[VDI_JOURNAL_MARKER_SIZE];

    if (host == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((marker_offset > host->size_bytes) ||
        ((host->size_bytes - marker_offset) <
         (uint64_t)VDI_JOURNAL_MARKER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    vdi_journal_build_marker(
        raw_marker,
        magic,
        journal_start,
        total_length);
    return vdi_host_write_at(
        host,
        marker_offset,
        raw_marker,
        sizeof(raw_marker));
}

static img_status vdi_journal_write_start_marker(
    vdi_host* host,
    uint64_t journal_start,
    uint64_t total_length)
{
    img_status status;

    if ((total_length > (UINT64_MAX - journal_start)) ||
        ((journal_start + total_length) >
         (UINT64_MAX - VDI_JOURNAL_MARKER_TAIL_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    /* The start marker is the last block; the apply marker slot sits just
     * before it, directly after the trailer. */
    status = vdi_journal_write_marker(
        host,
        journal_start + total_length +
            (uint64_t)VDI_JOURNAL_MARKER_SIZE,
        vdi_journal_start_magic,
        journal_start,
        total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_flush(host);
}

static img_status vdi_journal_write_apply_marker(
    vdi_host* host,
    uint64_t journal_start,
    uint64_t total_length)
{
    img_status status;

    if (total_length > (UINT64_MAX - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vdi_journal_write_marker(
        host,
        journal_start + total_length,
        vdi_journal_apply_magic,
        journal_start,
        total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_flush(host);
}

static void vdi_journal_abort(
    vdi_file_context* context,
    uint64_t journal_start)
{
    if ((context == NULL) || (context->host.stream == NULL)) {
        return;
    }
    if (journal_start < context->host.size_bytes) {
        /* No block was moved before the journal was durable, so dropping the
         * incomplete tail restores the pre-transaction image. */
        (void)vdi_host_resize(&context->host, journal_start);
        (void)vdi_host_flush(&context->host);
    }
}

img_status vdi_journal_clear(
    vdi_host* host,
    uint64_t journal_start,
    uint64_t total_length,
    uint64_t final_host_size)
{
    unsigned char raw_trailer[VDI_JOURNAL_TRAILER_SIZE];
    unsigned char zero_magic[8];
    img_status status;

    if ((host == NULL) || (total_length < (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(zero_magic, 0, sizeof(zero_magic));
    memset(raw_trailer, 0, sizeof(raw_trailer));
    memcpy(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
        vdi_journal_cleared_magic,
        sizeof(vdi_journal_cleared_magic));
    vdi_journal_store_u32(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_VERSION,
        VDI_JOURNAL_VERSION);
    vdi_journal_store_u32(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE,
        VDI_JOURNAL_TRAILER_SIZE);
    vdi_journal_store_u64(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START,
        journal_start);
    vdi_journal_store_u64(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH,
        total_length);

    /* Mark the journal committed-cleared first: from this point on a crash
     * leaves a committed image with a harmless tail instead of a replayable
     * journal.  Only then drop the magic and shrink the file. */
    status = vdi_host_write_at(
        host,
        journal_start + total_length - (uint64_t)VDI_JOURNAL_TRAILER_SIZE,
        raw_trailer,
        sizeof(raw_trailer));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_host_flush(host);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_host_write_at(host, journal_start, zero_magic, sizeof(zero_magic));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_host_flush(host);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = vdi_host_resize(host, final_host_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_flush(host);
}

img_status vdi_journal_write(
    vdi_file_context* context,
    vdi_transaction_plan* plan,
    const vdi_journal_layout* layout)
{
    unsigned char raw_header[VDI_JOURNAL_HEADER_SIZE];
    unsigned char raw_trailer[VDI_JOURNAL_TRAILER_SIZE];
    unsigned char buffer[64U * 1024U];
    uint32_t crc_table[256];
    uint32_t crc_state;
    uint32_t crc32;
    unsigned char* raw_map = NULL;
    unsigned char* raw_records = NULL;
    uint64_t journal_start;
    uint64_t required_size;
    uint64_t final_host_size;
    uint64_t records_bytes;
    uint32_t index;
    img_status status;

    if ((context == NULL) || (plan == NULL) || (layout == NULL) ||
        (context->host.stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((plan->target_block_map == NULL) || (plan->blocks_in_image == 0U)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->target_blocks_allocated > plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((plan->target_blocks_allocated != 0U) &&
        ((uint64_t)plan->total_block_span >
         (UINT64_MAX - (uint64_t)context->header.offset_data) /
             (uint64_t)plan->target_blocks_allocated)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    final_host_size = (uint64_t)context->header.offset_data +
        ((uint64_t)plan->target_blocks_allocated *
         (uint64_t)plan->total_block_span);
    journal_start = context->host.size_bytes;
    if (layout->total_length > (UINT64_MAX - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((journal_start + layout->total_length) >
        (UINT64_MAX - VDI_JOURNAL_MARKER_TAIL_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    required_size = journal_start + layout->total_length +
        VDI_JOURNAL_MARKER_TAIL_SIZE;

    records_bytes = (uint64_t)plan->move_count *
                    (uint64_t)VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (records_bytes > (uint64_t)SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    raw_map = (unsigned char*)calloc(
        1U,
        (size_t)layout->block_map_padded_bytes);
    if (layout->data_offset > layout->moves_offset) {
        raw_records = (unsigned char*)calloc(
            1U,
            (size_t)(layout->data_offset - layout->moves_offset));
        if (raw_records == NULL) {
            free(raw_map);
            return IMG_STATUS_NO_MEMORY;
        }
    }
    if (raw_map == NULL) {
        free(raw_records);
        return IMG_STATUS_NO_MEMORY;
    }

    status = vdi_host_resize(&context->host, required_size);
    if (status != IMG_STATUS_OK) {
        free(raw_map);
        free(raw_records);
        return status;
    }

    plan->journal_start = journal_start;
    plan->journal_length = layout->total_length;
    plan->final_host_size = final_host_size;

    /* Record the journal start before anything else.  It is flushed
     * immediately so that a crash anywhere in the payload write window still
     * leaves a way to locate the journal and truncate back to it. */
    status = vdi_journal_write_start_marker(
        &context->host,
        journal_start,
        layout->total_length);
    if (status != IMG_STATUS_OK) {
        vdi_journal_abort(context, journal_start);
        free(raw_map);
        free(raw_records);
        return status;
    }

    vdi_journal_crc32_build_table(crc_table);
    crc_state = UINT32_C(0xffffffff);

    /* Journal header first with a zero CRC so the CRC covers a deterministic
     * byte image; it is rewritten once the payload CRC is known. */
    vdi_journal_build_header(
        raw_header,
        plan,
        layout,
        journal_start,
        final_host_size,
        0U);
    crc_state = vdi_journal_crc32_update(
        crc_state,
        raw_header,
        sizeof(raw_header),
        crc_table);
    status = vdi_host_write_at(
        &context->host,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status == IMG_STATUS_OK) {
        vdi_journal_build_block_map(
            raw_map,
            context->block_map,
            plan->blocks_in_image,
            layout->block_map_padded_bytes);
        status = vdi_host_write_at(
            &context->host,
            journal_start + layout->original_map_offset,
            raw_map,
            (size_t)layout->block_map_padded_bytes);
        crc_state = vdi_journal_crc32_update(
            crc_state,
            raw_map,
            (size_t)layout->block_map_padded_bytes,
            crc_table);
    }
    if (status == IMG_STATUS_OK) {
        vdi_journal_build_block_map(
            raw_map,
            plan->target_block_map,
            plan->blocks_in_image,
            layout->block_map_padded_bytes);
        status = vdi_host_write_at(
            &context->host,
            journal_start + layout->target_map_offset,
            raw_map,
            (size_t)layout->block_map_padded_bytes);
        crc_state = vdi_journal_crc32_update(
            crc_state,
            raw_map,
            (size_t)layout->block_map_padded_bytes,
            crc_table);
    }
    if ((status == IMG_STATUS_OK) &&
        (layout->data_offset > layout->moves_offset)) {
        size_t records_span = (size_t)(layout->data_offset - layout->moves_offset);

        vdi_journal_build_move_records(raw_records, plan, layout);
        status = vdi_host_write_at(
            &context->host,
            journal_start + layout->moves_offset,
            raw_records,
            records_span);
        crc_state = vdi_journal_crc32_update(
            crc_state,
            raw_records,
            records_span,
            crc_table);
    }
    for (index = 0U;
         (status == IMG_STATUS_OK) && (index < plan->move_count);
         ++index) {
        uint64_t source_offset;
        uint64_t destination_offset;

        if ((plan->moves[index].src_origin_entry >= plan->blocks_in_image) ||
            (plan->moves[index].src_entry >= plan->blocks_in_image) ||
            (plan->moves[index].dst_entry >= plan->blocks_in_image)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        source_offset = vdi_get_block_host_base(
            context,
            plan->moves[index].src_origin_entry);
        destination_offset =
            journal_start + layout->data_offset +
            ((uint64_t)index * layout->span_padded);
        uint64_t copied = 0U;

        while (copied < (uint64_t)plan->total_block_span) {
            size_t chunk_size = sizeof(buffer);

            if ((uint64_t)chunk_size >
                ((uint64_t)plan->total_block_span - copied)) {
                chunk_size = (size_t)((uint64_t)plan->total_block_span - copied);
            }
            status = vdi_host_read_at(
                &context->host,
                source_offset + copied,
                buffer,
                chunk_size);
            if (status != IMG_STATUS_OK) {
                break;
            }
            status = vdi_host_write_at(
                &context->host,
                destination_offset + copied,
                buffer,
                chunk_size);
            if (status != IMG_STATUS_OK) {
                break;
            }
            crc_state = vdi_journal_crc32_update(
                crc_state,
                buffer,
                chunk_size,
                crc_table);
            copied += (uint64_t)chunk_size;
        }
    }

    free(raw_map);
    free(raw_records);

    if (status != IMG_STATUS_OK) {
        vdi_journal_abort(context, journal_start);
        return status;
    }

    crc32 = crc_state ^ UINT32_C(0xffffffff);
    vdi_journal_build_header(
        raw_header,
        plan,
        layout,
        journal_start,
        final_host_size,
        crc32);
    status = vdi_host_write_at(
        &context->host,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status == IMG_STATUS_OK) {
        vdi_journal_build_trailer(
            raw_trailer,
            journal_start,
            layout->total_length,
            crc32);
        status = vdi_host_write_at(
            &context->host,
            journal_start + layout->total_length -
                (uint64_t)VDI_JOURNAL_TRAILER_SIZE,
            raw_trailer,
            sizeof(raw_trailer));
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(&context->host);
    }
    if (status != IMG_STATUS_OK) {
        vdi_journal_abort(context, journal_start);
        return status;
    }

    /* The journal is durable but no block has been moved yet.  Persist an
     * explicit marker so recovery can tell "journal written, apply not
     * started" (roll back to journal_start) from "apply started" (replay).
     * A failure here keeps the journal on disk; reopening rolls it back. */
    status = vdi_journal_write_apply_marker(
        &context->host,
        journal_start,
        layout->total_length);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }

    plan->journal_written = 1;
    return IMG_STATUS_OK;
}

img_status vdi_transaction_begin(
    vdi_file_context* context,
    vdi_transaction_plan* plan)
{
    vdi_journal_layout layout;
    img_status status;

    if ((context == NULL) || (plan == NULL) || (context->host.stream == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->blocks_in_image != context->header.blocks_in_image) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->total_block_span != context->total_block_span) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = vdi_journal_build_layout(
        plan,
        context->block_map_bytes,
        context->block_map_padded_bytes,
        &layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_journal_write(context, plan, &layout);
}

img_status vdi_transaction_apply_moves(
    vdi_file_context* context,
    vdi_transaction_plan* plan)
{
    uint32_t index;

    if ((context == NULL) || (plan == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((plan->journal_written == 0) ||
        ((plan->move_count != 0U) && (plan->moves == NULL))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    for (index = 0U; index < plan->move_count; ++index) {
        const vdi_move_record* move = &plan->moves[index];
        img_status status;

        if ((move->dst_entry >= plan->blocks_in_image) ||
            (move->src_entry >= plan->blocks_in_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = vdi_copy_host_range(
            &context->host,
            vdi_get_block_host_base(context, move->dst_entry),
            vdi_get_block_host_base(context, move->src_entry),
            (uint64_t)plan->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return IMG_STATUS_OK;
}

img_status vdi_transaction_commit(
    vdi_file_context* context,
    vdi_transaction_plan* plan)
{
    img_status status;

    if ((context == NULL) || (plan == NULL) ||
        (plan->target_block_map == NULL) ||
        (plan->journal_written == 0)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->target_blocks_allocated > plan->blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memcpy(
        context->block_map,
        plan->target_block_map,
        (size_t)context->block_map_bytes);
    context->header.blocks_allocated = plan->target_blocks_allocated;
    memcpy(
        context->header.uuid_modify,
        plan->target_uuid_modify,
        sizeof(context->header.uuid_modify));

    status = vdi_store_block_map(context);
    if (status == IMG_STATUS_OK) {
        status = vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(&context->host);
    }
    if (status != IMG_STATUS_OK) {
        /* The journal stays on disk; reopening the image replays it. */
        context->recovery_required = 1;
        return status;
    }

    /* Only after the new map and header are durable is it safe to drop the
     * journal and shrink the host file. */
    status = vdi_journal_clear(
        &context->host,
        plan->journal_start,
        plan->journal_length,
        plan->final_host_size);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }

    status = vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        /* The committed map cannot be loaded back into a usable context; do
         * not let callers keep writing through a half-initialized state. */
        context->recovery_required = 1;
    }
    return status;
}
