#include "private.h"

static img_status vdi_journal_validate_crc(
    vdi_host* host,
    uint64_t journal_start,
    uint64_t total_length,
    uint32_t expected_crc32,
    unsigned char* raw_header)
{
    unsigned char buffer[64U * 1024U];
    uint32_t crc_table[256];
    uint32_t crc_state;
    uint64_t offset;
    uint64_t remaining;

    if ((host == NULL) || (raw_header == NULL) ||
        (total_length < (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    vdi_journal_crc32_build_table(crc_table);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_CRC32,
        0U);
    crc_state = vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_header,
        (size_t)VDI_JOURNAL_HEADER_SIZE,
        crc_table);

    offset = journal_start + (uint64_t)VDI_JOURNAL_HEADER_SIZE;
    remaining = total_length -
        (uint64_t)VDI_JOURNAL_HEADER_SIZE -
        (uint64_t)VDI_JOURNAL_TRAILER_SIZE;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = vdi_host_read_at(host, offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        crc_state = vdi_journal_crc32_update(
            crc_state,
            buffer,
            chunk_size,
            crc_table);
        offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }

    if ((crc_state ^ UINT32_C(0xffffffff)) != expected_crc32) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return IMG_STATUS_OK;
}

static img_status vdi_journal_read_target_map(
    vdi_host* host,
    uint64_t map_offset,
    const vdi_journal_layout* layout,
    uint32_t blocks_in_image,
    uint32_t target_blocks_allocated,
    unsigned char** raw_map_out,
    unsigned char** used_out)
{
    unsigned char* raw_map;
    unsigned char* used;
    uint32_t index;
    uint32_t used_count;
    img_status status;

    if ((host == NULL) || (layout == NULL) ||
        (raw_map_out == NULL) || (used_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    raw_map = (unsigned char*)calloc(1U, (size_t)layout->block_map_padded_bytes);
    used = (unsigned char*)calloc(1U, (size_t)blocks_in_image);
    if ((raw_map == NULL) || (used == NULL)) {
        free(raw_map);
        free(used);
        return IMG_STATUS_NO_MEMORY;
    }

    status = vdi_host_read_at(
        host,
        map_offset,
        raw_map,
        (size_t)layout->block_map_padded_bytes);
    if (status != IMG_STATUS_OK) {
        free(raw_map);
        free(used);
        return status;
    }

    used_count = 0U;
    for (index = 0U; index < blocks_in_image; ++index) {
        uint32_t entry = vdi_read_le32(
            raw_map + ((size_t)index * sizeof(uint32_t)));

        if (!vdi_block_is_allocated(entry)) {
            if (!vdi_block_is_free(entry) && !vdi_block_is_zero(entry)) {
                free(raw_map);
                free(used);
                return IMG_STATUS_LAYOUT_ERROR;
            }
            continue;
        }
        if (entry >= blocks_in_image) {
            free(raw_map);
            free(used);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (used[entry] != 0U) {
            free(raw_map);
            free(used);
            return IMG_STATUS_LAYOUT_ERROR;
        }
        used[entry] = 1U;
        used_count += 1U;
    }
    if (used_count != target_blocks_allocated) {
        free(raw_map);
        free(used);
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = target_blocks_allocated; index < blocks_in_image; ++index) {
        if (used[index] != 0U) {
            free(raw_map);
            free(used);
            return IMG_STATUS_LAYOUT_ERROR;
        }
    }

    *raw_map_out = raw_map;
    *used_out = used;
    return IMG_STATUS_OK;
}

static img_status vdi_journal_rollback(
    vdi_host* host,
    uint64_t journal_start)
{
    img_status status;

    if ((host == NULL) || (journal_start > host->size_bytes)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    /* No block was moved before the journal (and its apply marker) became
     * durable, so dropping the uncommitted tail restores the original image.
     * This is idempotent: after the truncation the file is back at the size
     * the on-disk header describes. */
    status = vdi_host_resize(host, journal_start);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return vdi_host_flush(host);
}

/* A marker block has three observable states.  A torn one-block write can
 * leave either the full magic with bad fields/CRC, or only a leading prefix
 * of the magic followed by zeros; both are half-written (uncommitted) markers
 * rather than complete records that must be rejected. */
typedef enum vdi_journal_marker_state {
    VDI_JOURNAL_MARKER_ABSENT = 0,
    VDI_JOURNAL_MARKER_VALID = 1,
    VDI_JOURNAL_MARKER_PARTIAL = 2
} vdi_journal_marker_state;

/* A marker slot is a torn magic write when the bytes already on the medium are
 * a non-empty prefix of the marker magic and every remaining byte is still
 * zero.  The zero tail is what separates a write interrupted inside the magic
 * from foreign garbage: a marker slot is zero when first used, so an
 * interrupted one-block write can only have written a prefix.  An all-zero
 * slot (empty prefix) is the ABSENT state, and a fully matching magic is
 * classified by the field and CRC checks, so only shorter prefix lengths
 * qualify here. */
static int vdi_journal_slot_is_magic_prefix(
    const unsigned char raw_marker[VDI_JOURNAL_MARKER_SIZE],
    const unsigned char magic[8])
{
    size_t prefix;
    size_t index;

    for (prefix = 0U; prefix < 8U; ++prefix) {
        if (raw_marker[prefix] != magic[prefix]) {
            break;
        }
    }
    if ((prefix == 0U) || (prefix == 8U)) {
        return 0;
    }
    for (index = prefix;
         index < (size_t)VDI_JOURNAL_MARKER_SIZE;
         ++index) {
        if (raw_marker[index] != 0U) {
            return 0;
        }
    }
    return 1;
}

/* Read one version 2 marker block at an explicit offset.  ABSENT means the
 * magic does not match; VALID means every field and the CRC check out;
 * PARTIAL means the slot holds a written prefix of the marker (the magic, or
 * only the beginning of the magic, followed by zeros) but the marker did not
 * commit.  PARTIAL is the signature of a marker write that was interrupted. */
static img_status vdi_journal_read_marker(
    vdi_host* host,
    uint64_t marker_offset,
    const unsigned char magic[8],
    vdi_journal_marker_state* state_out,
    uint64_t* journal_start_out,
    uint64_t* total_length_out)
{
    unsigned char raw_marker[VDI_JOURNAL_MARKER_SIZE];
    uint32_t crc_table[256];
    uint32_t crc_state;
    uint32_t stored_crc32;
    uint64_t journal_start;
    uint64_t total_length;
    img_status status;

    if ((host == NULL) || (magic == NULL) || (state_out == NULL) ||
        (journal_start_out == NULL) || (total_length_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *state_out = VDI_JOURNAL_MARKER_ABSENT;
    status = vdi_host_read_at(
        host,
        marker_offset,
        raw_marker,
        sizeof(raw_marker));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (memcmp(
            raw_marker + VDI_JOURNAL_MARKER_OFFSET_MAGIC,
            magic,
            8U) != 0) {
        /* The magic is not complete.  If what was written is exactly a prefix
         * of it and the untouched rest is still zero, the one-block marker
         * write was interrupted inside the magic: that is an uncommitted
         * marker, not an absent one.  Any other non-zero content is foreign
         * garbage and stays ABSENT so the caller rejects it. */
        if (vdi_journal_slot_is_magic_prefix(raw_marker, magic) != 0) {
            *state_out = VDI_JOURNAL_MARKER_PARTIAL;
        }
        return IMG_STATUS_OK;
    }

    /* The magic matched.  Fields or CRC that do not validate mean the marker
     * write did not complete, so it is not committed.  No block moves before
     * the apply marker is durable, and the start marker is written before the
     * journal header, so both states can be treated as "marker absent" by the
     * caller without guessing at a half-applied transaction. */
    if ((vdi_read_le32(
             raw_marker + VDI_JOURNAL_MARKER_OFFSET_VERSION) !=
         VDI_JOURNAL_VERSION) ||
        (vdi_read_le32(
             raw_marker + VDI_JOURNAL_MARKER_OFFSET_MARKER_SIZE) !=
         VDI_JOURNAL_MARKER_SIZE)) {
        *state_out = VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }
    journal_start = vdi_journal_load_u64(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_JOURNAL_START);
    total_length = vdi_journal_load_u64(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_TOTAL_LENGTH);
    if (total_length > (UINT64_MAX - journal_start)) {
        *state_out = VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }
    if (total_length <
        ((uint64_t)VDI_JOURNAL_HEADER_SIZE +
         (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        *state_out = VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }

    stored_crc32 = vdi_read_le32(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_CRC32);
    vdi_journal_store_u32(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_CRC32,
        0U);
    vdi_journal_crc32_build_table(crc_table);
    crc_state = vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_marker,
        (size_t)VDI_JOURNAL_MARKER_CRC_BYTES,
        crc_table);
    if ((crc_state ^ UINT32_C(0xffffffff)) != stored_crc32) {
        *state_out = VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }

    *state_out = VDI_JOURNAL_MARKER_VALID;
    *journal_start_out = journal_start;
    *total_length_out = total_length;
    return IMG_STATUS_OK;
}

static img_status vdi_journal_marker_slot_is_empty(
    vdi_host* host,
    uint64_t marker_offset,
    int* empty)
{
    unsigned char raw_marker[VDI_JOURNAL_MARKER_SIZE];
    size_t index;
    img_status status;

    if ((host == NULL) || (empty == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_host_read_at(
        host,
        marker_offset,
        raw_marker,
        sizeof(raw_marker));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    *empty = 1;
    for (index = 0U; index < sizeof(raw_marker); ++index) {
        if (raw_marker[index] != 0U) {
            *empty = 0;
            break;
        }
    }
    return IMG_STATUS_OK;
}

/* Report whether every byte in [offset, host->size_bytes) is zero.  The
 * scan stops at the first non-zero byte. */
static img_status vdi_journal_tail_is_zero(
    vdi_host* host,
    uint64_t offset,
    int* all_zero)
{
    unsigned char buffer[64U * 1024U];
    uint64_t remaining;

    if ((host == NULL) || (all_zero == NULL) ||
        (offset > host->size_bytes)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *all_zero = 1;
    remaining = host->size_bytes - offset;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        size_t index;
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = vdi_host_read_at(host, offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        for (index = 0U; index < chunk_size; ++index) {
            if (buffer[index] != 0U) {
                *all_zero = 0;
                return IMG_STATUS_OK;
            }
        }
        offset += (uint64_t)chunk_size;
        remaining -= (uint64_t)chunk_size;
    }
    return IMG_STATUS_OK;
}

/* Load the block map described by the on-disk header.  Recovery runs before
 * the normal block map load, so it needs its own read of the entries; the
 * extent calculation itself is shared with layout.c. */
static img_status vdi_journal_read_block_map_entries(
    vdi_host* host,
    const vdi_file_context* context,
    uint32_t** block_map_out)
{
    unsigned char buffer[64U * 1024U];
    uint32_t* block_map;
    uint32_t blocks_in_image;
    uint32_t index;
    uint64_t offset;
    img_status status;

    if ((host == NULL) || (context == NULL) || (block_map_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    blocks_in_image = context->header.blocks_in_image;
    if (blocks_in_image == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    block_map = (uint32_t*)calloc(
        (size_t)blocks_in_image,
        sizeof(uint32_t));
    if (block_map == NULL) {
        return IMG_STATUS_NO_MEMORY;
    }

    index = 0U;
    offset = (uint64_t)context->header.offset_bmap;
    while (index < blocks_in_image) {
        uint32_t entries = blocks_in_image - index;
        size_t bytes;
        uint32_t entry_index;

        if (entries > (uint32_t)(sizeof(buffer) / sizeof(uint32_t))) {
            entries = (uint32_t)(sizeof(buffer) / sizeof(uint32_t));
        }
        bytes = (size_t)entries * sizeof(uint32_t);
        status = vdi_host_read_at(host, offset, buffer, bytes);
        if (status != IMG_STATUS_OK) {
            free(block_map);
            return status;
        }
        for (entry_index = 0U; entry_index < entries; ++entry_index) {
            block_map[index + entry_index] = vdi_read_le32(
                buffer + ((size_t)entry_index * sizeof(uint32_t)));
        }
        index += entries;
        offset += (uint64_t)bytes;
    }

    *block_map_out = block_map;
    return IMG_STATUS_OK;
}

static img_status vdi_journal_data_region_end(
    vdi_host* host,
    const vdi_file_context* context,
    uint64_t* data_end_out)
{
    uint32_t* block_map = NULL;
    unsigned char* used = NULL;
    img_status status;

    if ((host == NULL) || (context == NULL) || (data_end_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = vdi_journal_read_block_map_entries(
        host,
        context,
        &block_map);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    /* Recovery truncates the tail based on this extent, so the block map must
     * be fully validated first: duplicate or out-of-range entries make the
     * image invalid and must be reported before the host file is modified.
     * The scratch array enables the duplicate check in the shared extent
     * routine. */
    used = (unsigned char*)calloc(
        (size_t)context->header.blocks_in_image,
        sizeof(unsigned char));
    if (used == NULL) {
        free(block_map);
        return IMG_STATUS_NO_MEMORY;
    }
    status = vdi_block_map_data_end(
        context,
        block_map,
        used,
        data_end_out);
    free(used);
    free(block_map);
    return status;
}

static img_status replay_journal(
    vdi_host* host,
    vdi_file_context* context,
    const unsigned char* raw_trailer,
    uint64_t journal_start,
    uint64_t total_length,
    uint64_t file_size,
    int has_expected_end,
    uint64_t expected_end,
    int v2_journal,
    uint32_t trailer_version,
    int roll_forward)
{
    unsigned char raw_header[VDI_JOURNAL_HEADER_SIZE];
    vdi_journal_layout layout;
    unsigned char* raw_map = NULL;
    unsigned char* used = NULL;
    uint64_t final_host_size;
    uint32_t target_blocks_allocated;
    uint32_t move_count;
    uint32_t trailer_crc32;
    uint32_t header_crc32;
    uint32_t index;
    img_status status;

    if (journal_start > file_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((has_expected_end != 0) && (journal_start < expected_end)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (v2_journal != 0) {
        if ((total_length > (file_size - journal_start)) ||
            ((file_size - journal_start - total_length) !=
             VDI_JOURNAL_MARKER_TAIL_SIZE)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else if (total_length != (file_size - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (total_length <
        ((uint64_t)VDI_JOURNAL_HEADER_SIZE +
         (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    trailer_crc32 = vdi_read_le32(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_CRC32);

    status = vdi_host_read_at(
        host,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (memcmp(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_MAGIC,
            vdi_journal_magic,
            sizeof(vdi_journal_magic)) != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((vdi_read_le32(
             raw_header + VDI_JOURNAL_HEADER_OFFSET_VERSION) !=
         trailer_version) ||
        (vdi_read_le32(
             raw_header + VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE) !=
         VDI_JOURNAL_HEADER_SIZE) ||
        (vdi_read_le32(
             raw_header + VDI_JOURNAL_HEADER_OFFSET_FLAGS) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START) !=
        journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE) !=
        journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    header_crc32 = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_CRC32);
    if (header_crc32 != trailer_crc32) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = vdi_journal_validate_layout(
        raw_header,
        context,
        total_length,
        &header_crc32,
        &layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    target_blocks_allocated = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED);
    move_count = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT);
    final_host_size = vdi_journal_load_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE);
    if (final_host_size !=
        (uint64_t)context->header.offset_data +
            ((uint64_t)target_blocks_allocated *
             (uint64_t)context->total_block_span)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (final_host_size > journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = vdi_journal_validate_crc(
        host,
        journal_start,
        total_length,
        header_crc32,
        raw_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = vdi_journal_read_target_map(
        host,
        journal_start + layout.target_map_offset,
        &layout,
        context->header.blocks_in_image,
        target_blocks_allocated,
        &raw_map,
        &used);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    for (index = 0U; index < move_count; ++index) {
        unsigned char raw_record[VDI_JOURNAL_MOVE_RECORD_SIZE];
        uint32_t dst_entry;
        uint32_t src_entry;
        uint32_t src_origin_entry;
        uint64_t data_offset;
        uint64_t data_length;

        status = vdi_host_read_at(
            host,
            journal_start + layout.moves_offset +
                ((uint64_t)index * (uint64_t)VDI_JOURNAL_MOVE_RECORD_SIZE),
            raw_record,
            sizeof(raw_record));
        if (status != IMG_STATUS_OK) {
            break;
        }
        dst_entry = vdi_read_le32(
            raw_record + VDI_JOURNAL_MOVE_OFFSET_DST);
        src_entry = vdi_read_le32(
            raw_record + VDI_JOURNAL_MOVE_OFFSET_SRC);
        src_origin_entry = vdi_read_le32(
            raw_record + VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN);
        data_offset = vdi_journal_load_u64(
            raw_record + VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET);
        data_length = vdi_journal_load_u64(
            raw_record + VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH);

        if ((dst_entry >= context->header.blocks_in_image) ||
            (src_entry >= context->header.blocks_in_image) ||
            (src_origin_entry >= context->header.blocks_in_image)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        if (data_length != (uint64_t)context->total_block_span) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        if (data_offset !=
            layout.data_offset + ((uint64_t)index * layout.span_padded)) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        if ((data_offset > layout.data_end) ||
            (data_length > (layout.data_end - data_offset))) {
            status = IMG_STATUS_LAYOUT_ERROR;
            break;
        }
        if (roll_forward == 0) {
            /* Validation-only pass: the journal is complete but the apply
             * marker is absent, so no byte of the data region may change. */
            continue;
        }
        if (used[dst_entry] == 0U) {
            /* Intermediate destination of a move chain; the final block map
             * does not reference it, so it does not need a replay write. */
            continue;
        }
        status = vdi_copy_host_range(
            host,
            vdi_get_block_host_base(context, dst_entry),
            journal_start + data_offset,
            data_length);
        if (status != IMG_STATUS_OK) {
            break;
        }
    }

    if ((status == IMG_STATUS_OK) && (roll_forward == 0)) {
        /* The complete journal validates, and the apply phase never started.
         * Return the host to its pre-transaction size; the on-disk header
         * and block map were never modified. */
        free(raw_map);
        free(used);
        return vdi_journal_rollback(host, journal_start);
    }

    if (status == IMG_STATUS_OK) {
        status = vdi_host_write_at(
            host,
            context->header.offset_bmap,
            raw_map,
            (size_t)layout.block_map_padded_bytes);
    }
    if (status == IMG_STATUS_OK) {
        context->header.blocks_allocated = target_blocks_allocated;
        memcpy(
            context->header.uuid_modify,
            raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID,
            sizeof(context->header.uuid_modify));
        status = vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_host_flush(host);
    }
    if (status == IMG_STATUS_OK) {
        status = vdi_journal_clear(
            host,
            journal_start,
            total_length,
            final_host_size);
    }

    free(raw_map);
    free(used);
    return status;
}

img_status vdi_recover_journal(
    vdi_host* host,
    vdi_file_context* context)
{
    unsigned char raw_trailer[VDI_JOURNAL_TRAILER_SIZE];
    unsigned char raw_header[VDI_JOURNAL_HEADER_SIZE];
    vdi_journal_marker_state start_marker_state;
    vdi_journal_marker_state apply_marker_state;
    uint64_t expected_end;
    uint64_t file_size;
    uint64_t journal_start;
    uint64_t total_length;
    uint64_t marker_journal_start;
    uint64_t marker_total_length;
    uint64_t trailer_offset;
    uint32_t trailer_version;
    uint32_t header_version;
    int roll_forward = 0;
    int apply_marker;
    int v2_journal;
    int tail_zero;
    int has_expected_end;
    int slot_empty;
    img_status status;

    if ((host == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->header.image_type == VDI_IMAGE_TYPE_FIXED) {
        /* Only normal and diff images move block data; a fixed image never
         * carries a journal. */
        uint64_t expected_size;
        if ((uint64_t)context->header.blocks_in_image >
            ((UINT64_MAX - (uint64_t)context->header.offset_data) /
             (uint64_t)context->total_block_span)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        expected_size = (uint64_t)context->header.offset_data +
            ((uint64_t)context->header.blocks_in_image *
             (uint64_t)context->total_block_span);
        if (host->size_bytes == expected_size) {
            return IMG_STATUS_OK;
        }
        return IMG_STATUS_LAYOUT_ERROR;
    }

    file_size = host->size_bytes;
    expected_end = 0U;
    journal_start = 0U;
    total_length = 0U;
    marker_journal_start = 0U;
    marker_total_length = 0U;
    apply_marker = 0;
    v2_journal = 0;
    has_expected_end = 0;
    slot_empty = 0;
    if (file_size < (uint64_t)context->header.offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    /* Version 2 journals end with a start marker that records where the
     * journal begins, even when the trailer never landed. */
    status = vdi_journal_read_marker(
        host,
        file_size - (uint64_t)VDI_JOURNAL_MARKER_SIZE,
        vdi_journal_start_magic,
        &start_marker_state,
        &journal_start,
        &total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (start_marker_state == VDI_JOURNAL_MARKER_VALID) {
        v2_journal = 1;
        if ((journal_start < (uint64_t)context->header.offset_data) ||
            (journal_start > file_size) ||
            (total_length > (file_size - journal_start)) ||
            ((file_size - journal_start - total_length) !=
             VDI_JOURNAL_MARKER_TAIL_SIZE)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        trailer_offset = journal_start + total_length -
            (uint64_t)VDI_JOURNAL_TRAILER_SIZE;
        status = vdi_host_read_at(
            host,
            trailer_offset,
            raw_trailer,
            sizeof(raw_trailer));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                vdi_journal_cleared_magic,
                sizeof(vdi_journal_cleared_magic)) == 0) {
            /* The commit step writes the cleared trailer before dropping
             * the header magic, so this is a completed transaction whose
             * final truncation was interrupted.  The magic alone is the
             * authoritative signal: the committed map/header were already
             * flushed, and the start marker above bounds the tail. */
            return IMG_STATUS_OK;
        }

        status = vdi_journal_read_marker(
            host,
            journal_start + total_length,
            vdi_journal_apply_magic,
            &apply_marker_state,
            &marker_journal_start,
            &marker_total_length);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (apply_marker_state == VDI_JOURNAL_MARKER_VALID) {
            if ((marker_journal_start != journal_start) ||
                (marker_total_length != total_length)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            apply_marker = 1;
        } else if (apply_marker_state == VDI_JOURNAL_MARKER_ABSENT) {
            status = vdi_journal_marker_slot_is_empty(
                host,
                journal_start + total_length,
                &slot_empty);
            if (status != IMG_STATUS_OK) {
                return status;
            }
        }
        /* PARTIAL apply marker: its write was interrupted before it
         * committed, so no block moved.  Treat it as an absent marker and
         * fall through to the validation-only rollback below. */

        if (memcmp(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                vdi_journal_end_magic,
                sizeof(vdi_journal_end_magic)) != 0) {
            /* No valid trailer: the payload or trailer write was
             * interrupted.  If any apply marker (committed or torn) exists
             * the transaction may have started, so this is corruption and
             * must not be rolled back.  Otherwise the start marker proves the
             * data region is untouched and the tail can be dropped. */
            if ((apply_marker != 0) ||
                (apply_marker_state != VDI_JOURNAL_MARKER_ABSENT) ||
                (slot_empty == 0)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            return vdi_journal_rollback(host, journal_start);
        }
        if ((vdi_read_le32(
                 raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_VERSION) !=
             VDI_JOURNAL_VERSION) ||
            (vdi_read_le32(
                 raw_trailer +
                 VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE) !=
             VDI_JOURNAL_TRAILER_SIZE) ||
            (vdi_journal_load_u64(
                 raw_trailer +
                 VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START) !=
             journal_start) ||
            (vdi_journal_load_u64(
                 raw_trailer +
                 VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH) !=
             total_length)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if ((apply_marker == 0) &&
            (apply_marker_state == VDI_JOURNAL_MARKER_ABSENT) &&
            (slot_empty == 0)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        trailer_version = VDI_JOURNAL_VERSION;
        roll_forward = apply_marker;
    } else if (start_marker_state == VDI_JOURNAL_MARKER_PARTIAL) {
        /* The start marker is written before the journal header and before
         * any block moves, so a half-written start marker (magic complete but
         * fields/CRC bad, or only a prefix of the magic followed by zeros)
         * proves this is an uncommitted tail extension.  Drop it back to the
         * data end computed from the block map; a torn marker is not a
         * complete journal record and must not make the image unopenable.
         * The extent routine also validates the block map, so an invalid map
         * is rejected before the file is touched. */
        status = vdi_journal_data_region_end(
            host,
            context,
            &expected_end);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (file_size < expected_end) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        return vdi_journal_rollback(host, expected_end);
    } else {
        /* Neither a start marker nor a trailer. */
        status = vdi_journal_data_region_end(
            host,
            context,
            &expected_end);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        has_expected_end = 1;
        if (file_size < expected_end) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if (file_size == expected_end) {
            return IMG_STATUS_OK;
        }
        if ((file_size - expected_end) <
            (uint64_t)VDI_JOURNAL_TRAILER_SIZE) {
            /* A tail too small to hold even a cleared marker cannot be ours;
             * do not guess, the image layout is not what the header
             * describes. */
            return IMG_STATUS_LAYOUT_ERROR;
        }

        status = vdi_host_read_at(
            host,
            file_size - (uint64_t)VDI_JOURNAL_TRAILER_SIZE,
            raw_trailer,
            sizeof(raw_trailer));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                vdi_journal_cleared_magic,
                sizeof(vdi_journal_cleared_magic)) == 0) {
            /* Commit completed, only the truncation to the final size was
             * interrupted.  The committed map/header are authoritative; the
             * cleared magic is the commit signal even if the rest of the
             * trailer write was torn. */
            return IMG_STATUS_OK;
        }
        if (memcmp(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                vdi_journal_end_magic,
                sizeof(vdi_journal_end_magic)) == 0) {
            /* Legacy version 1 journal (no markers).  Replay exactly as
             * before, so an interrupted apply still rolls forward. */
            trailer_version = vdi_read_le32(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_VERSION);
            if (trailer_version != VDI_JOURNAL_VERSION_LEGACY) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if (vdi_read_le32(
                    raw_trailer +
                    VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE) !=
                VDI_JOURNAL_TRAILER_SIZE) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            journal_start = vdi_journal_load_u64(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START);
            total_length = vdi_journal_load_u64(
                raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH);
            roll_forward = 1;
        } else {
            /* One crash window leaves exactly this state:
             * vdi_journal_write() calls vdi_host_resize() to extend the
             * host before it writes the start marker, so a crash after the
             * resize became durable but before the marker flush leaves
             * [expected_end, file_size) all zeros.  The on-disk header still
             * describes the pre-transaction end of the data region (the
             * transaction never rewrites the header, block map or data before
             * its journal is durable), so expected_end is a trustworthy
             * original length, and a VDI host file never carries zero padding
             * past its allocated data.  An all-zero tail is therefore
             * provably the uncommitted extension and can be dropped.  Any
             * non-zero byte (a partially written header, payload or marker,
             * or garbage) fails the test and keeps the existing
             * legacy-rollback / reject behaviour below. */
            status = vdi_journal_tail_is_zero(
                host,
                expected_end,
                &tail_zero);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (tail_zero != 0) {
                return vdi_journal_rollback(host, expected_end);
            }

            /* Otherwise only a legacy journal write interrupted before its
             * trailer can be rolled back, and only when its header sits
             * exactly at the old data end. */
            status = vdi_host_read_at(
                host,
                expected_end,
                raw_header,
                sizeof(raw_header));
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (memcmp(
                    raw_header + VDI_JOURNAL_HEADER_OFFSET_MAGIC,
                    vdi_journal_magic,
                    sizeof(vdi_journal_magic)) != 0) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            header_version = vdi_read_le32(
                raw_header + VDI_JOURNAL_HEADER_OFFSET_VERSION);
            /* Only a legacy (version 1) journal can reach this state: its
             * header is written before any marker exists.  A version 2
             * journal writes and flushes its start marker before the header,
             * so a version 2 header with no valid start marker is a damaged
             * image and must be rejected rather than rolled back. */
            if (header_version != VDI_JOURNAL_VERSION_LEGACY) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if ((vdi_read_le32(
                     raw_header + VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE) !=
                 VDI_JOURNAL_HEADER_SIZE) ||
                (vdi_read_le32(
                     raw_header + VDI_JOURNAL_HEADER_OFFSET_FLAGS) != 0U) ||
                (vdi_journal_load_u64(
                     raw_header +
                     VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START) !=
                 expected_end) ||
                (vdi_journal_load_u64(
                     raw_header +
                     VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE) !=
                 expected_end)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            return vdi_journal_rollback(host, expected_end);
        }
    }

    return replay_journal(
        host, context, raw_trailer,
        journal_start, total_length, file_size, has_expected_end, expected_end, v2_journal, trailer_version, roll_forward);
}
