#include "private.h"

static uint64_t vdi_journal_align_u64(uint64_t value, uint64_t* aligned)
{
    if (value > (UINT64_MAX - (uint64_t)(VDI_JOURNAL_ALIGNMENT - 1U))) {
        return 0U;
    }
    *aligned = (value + (uint64_t)(VDI_JOURNAL_ALIGNMENT - 1U)) &
               ~((uint64_t)VDI_JOURNAL_ALIGNMENT - 1U);
    return 1U;
}

img_status vdi_journal_build_layout(
    const vdi_transaction_plan* plan,
    uint32_t block_map_bytes,
    uint32_t block_map_padded_bytes,
    vdi_journal_layout* layout)
{
    uint64_t records_bytes;
    uint64_t records_padded;
    uint64_t data_bytes;

    if ((plan == NULL) || (layout == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((block_map_bytes == 0U) || (block_map_padded_bytes == 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((block_map_padded_bytes % VDI_JOURNAL_ALIGNMENT) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->block_map_bytes = block_map_bytes;
    layout->block_map_padded_bytes = block_map_padded_bytes;
    layout->original_map_offset = (uint64_t)VDI_JOURNAL_HEADER_SIZE;
    layout->target_map_offset =
        layout->original_map_offset + (uint64_t)block_map_padded_bytes;
    layout->moves_offset =
        layout->target_map_offset + (uint64_t)block_map_padded_bytes;

    records_bytes = (uint64_t)plan->move_count *
                    (uint64_t)VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (vdi_journal_align_u64(records_bytes, &records_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vdi_journal_align_u64(
            (uint64_t)plan->total_block_span,
            &layout->span_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->data_offset = layout->moves_offset + records_padded;
    if ((plan->move_count != 0U) &&
        (layout->span_padded > (UINT64_MAX - layout->data_offset) /
                                   (uint64_t)plan->move_count)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    data_bytes = (uint64_t)plan->move_count * layout->span_padded;
    layout->data_end = layout->data_offset + data_bytes;
    if (layout->data_end >
        (UINT64_MAX - (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->total_length =
        layout->data_end + (uint64_t)VDI_JOURNAL_TRAILER_SIZE;
    return IMG_STATUS_OK;
}

img_status vdi_journal_validate_layout(
    const unsigned char* raw_header,
    const vdi_file_context* context,
    uint64_t total_length,
    uint32_t* crc32,
    vdi_journal_layout* layout)
{
    uint32_t blocks_in_image;
    uint32_t target_blocks_allocated;
    uint32_t move_count;
    uint32_t span;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint64_t records_bytes;
    uint64_t records_padded;
    uint64_t expected_data_end;

    if ((raw_header == NULL) || (context == NULL) ||
        (crc32 == NULL) || (layout == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    blocks_in_image = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE);
    target_blocks_allocated = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED);
    move_count = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT);
    span = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN);
    block_map_bytes = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES);
    block_map_padded_bytes = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES);

    if (vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH) !=
        total_length) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((blocks_in_image == 0U) ||
        (blocks_in_image != context->header.blocks_in_image)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (target_blocks_allocated > blocks_in_image) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((span == 0U) || (span != context->total_block_span)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((block_map_bytes == 0U) || (block_map_bytes != context->block_map_bytes)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((block_map_padded_bytes == 0U) ||
        (block_map_padded_bytes != context->block_map_padded_bytes) ||
        ((block_map_padded_bytes % VDI_JOURNAL_ALIGNMENT) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (block_map_bytes > block_map_padded_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->block_map_bytes = block_map_bytes;
    layout->block_map_padded_bytes = block_map_padded_bytes;
    layout->original_map_offset =
        vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET);
    layout->target_map_offset =
        vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET);
    layout->moves_offset =
        vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET);
    layout->data_offset =
        vdi_journal_load_u64(
            raw_header + VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET);

    if (layout->original_map_offset !=
        (uint64_t)VDI_JOURNAL_HEADER_SIZE) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (layout->target_map_offset !=
        layout->original_map_offset + (uint64_t)block_map_padded_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (layout->moves_offset !=
        layout->target_map_offset + (uint64_t)block_map_padded_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    records_bytes = (uint64_t)move_count *
                    (uint64_t)VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (vdi_journal_align_u64(records_bytes, &records_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (layout->data_offset != layout->moves_offset + records_padded) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (vdi_journal_align_u64(
            (uint64_t)span,
            &layout->span_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((move_count != 0U) &&
        (layout->span_padded >
         (UINT64_MAX - layout->data_offset) / (uint64_t)move_count)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->data_end = layout->data_offset +
        ((uint64_t)move_count * layout->span_padded);
    if (layout->data_end >
        (UINT64_MAX - (uint64_t)VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    expected_data_end = total_length -
        (uint64_t)VDI_JOURNAL_TRAILER_SIZE;
    if (layout->data_end != expected_data_end) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->total_length = total_length;

    *crc32 = vdi_read_le32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_CRC32);
    return IMG_STATUS_OK;
}
