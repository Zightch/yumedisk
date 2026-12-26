#include "private.h"

const unsigned char vdi_journal_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'R', 'N', '1'
};
const unsigned char vdi_journal_end_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'E', 'N', 'D'
};
const unsigned char vdi_journal_cleared_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'C', 'L', 'R'
};
const unsigned char vdi_journal_apply_magic[8] = {
    'Y', 'D', 'V', 'I', 'A', 'P', 'P', 'L'
};
const unsigned char vdi_journal_start_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'S', 'T', 'R'
};

void vdi_journal_store_u32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

void vdi_journal_store_u64(unsigned char* data, uint64_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
    data[4] = (unsigned char)((value >> 32U) & 0xffU);
    data[5] = (unsigned char)((value >> 40U) & 0xffU);
    data[6] = (unsigned char)((value >> 48U) & 0xffU);
    data[7] = (unsigned char)((value >> 56U) & 0xffU);
}

uint64_t vdi_journal_load_u64(const unsigned char* data)
{
    return ((uint64_t)data[0]) |
           ((uint64_t)data[1] << 8U) |
           ((uint64_t)data[2] << 16U) |
           ((uint64_t)data[3] << 24U) |
           ((uint64_t)data[4] << 32U) |
           ((uint64_t)data[5] << 40U) |
           ((uint64_t)data[6] << 48U) |
           ((uint64_t)data[7] << 56U);
}

void vdi_journal_crc32_build_table(uint32_t table[256])
{
    uint32_t index;

    for (index = 0U; index < 256U; ++index) {
        uint32_t value = index;
        uint32_t bit;

        for (bit = 0U; bit < 8U; ++bit) {
            if ((value & 1U) != 0U) {
                value = UINT32_C(0xedb88320) ^ (value >> 1U);
            } else {
                value = value >> 1U;
            }
        }
        table[index] = value;
    }
}

uint32_t vdi_journal_crc32_update(
    uint32_t state,
    const unsigned char* data,
    size_t length,
    const uint32_t table[256])
{
    size_t index;

    for (index = 0U; index < length; ++index) {
        state = table[(state ^ (uint32_t)data[index]) & 0xffU] ^ (state >> 8U);
    }
    return state;
}

void vdi_journal_build_header(
    unsigned char* raw_header,
    const vdi_transaction_plan* plan,
    const vdi_journal_layout* layout,
    uint64_t journal_start,
    uint64_t final_host_size,
    uint32_t crc32)
{
    memset(raw_header, 0, VDI_JOURNAL_HEADER_SIZE);
    memcpy(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_MAGIC,
        vdi_journal_magic,
        sizeof(vdi_journal_magic));
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_VERSION,
        VDI_JOURNAL_VERSION);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE,
        VDI_JOURNAL_HEADER_SIZE);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH,
        layout->total_length);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_CRC32,
        crc32);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_FLAGS,
        0U);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE,
        plan->blocks_in_image);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED,
        plan->target_blocks_allocated);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT,
        plan->move_count);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN,
        plan->total_block_span);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET,
        layout->original_map_offset);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET,
        layout->target_map_offset);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET,
        layout->moves_offset);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET,
        layout->data_offset);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE,
        final_host_size);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START,
        journal_start);
    vdi_journal_store_u64(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE,
        journal_start);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES,
        layout->block_map_bytes);
    vdi_journal_store_u32(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES,
        layout->block_map_padded_bytes);
    memcpy(
        raw_header + VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID,
        plan->target_uuid_modify,
        sizeof(plan->target_uuid_modify));
}

void vdi_journal_build_trailer(
    unsigned char* raw_trailer,
    uint64_t journal_start,
    uint64_t total_length,
    uint32_t crc32)
{
    memset(raw_trailer, 0, VDI_JOURNAL_TRAILER_SIZE);
    memcpy(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
        vdi_journal_end_magic,
        sizeof(vdi_journal_end_magic));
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
    vdi_journal_store_u32(
        raw_trailer + VDI_JOURNAL_TRAILER_OFFSET_CRC32,
        crc32);
}

void vdi_journal_build_marker(
    unsigned char* raw_marker,
    const unsigned char magic[8],
    uint64_t journal_start,
    uint64_t total_length)
{
    uint32_t crc_table[256];
    uint32_t crc_state;

    memset(raw_marker, 0, VDI_JOURNAL_MARKER_SIZE);
    memcpy(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_MAGIC,
        magic,
        8U);
    vdi_journal_store_u32(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_VERSION,
        VDI_JOURNAL_VERSION);
    vdi_journal_store_u32(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_MARKER_SIZE,
        VDI_JOURNAL_MARKER_SIZE);
    vdi_journal_store_u64(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_JOURNAL_START,
        journal_start);
    vdi_journal_store_u64(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_TOTAL_LENGTH,
        total_length);

    /* The CRC field itself is part of the covered range but is zero while
     * the checksum is computed, mirroring the journal header convention. */
    vdi_journal_crc32_build_table(crc_table);
    crc_state = vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_marker,
        (size_t)VDI_JOURNAL_MARKER_CRC_BYTES,
        crc_table);
    vdi_journal_store_u32(
        raw_marker + VDI_JOURNAL_MARKER_OFFSET_CRC32,
        crc_state ^ UINT32_C(0xffffffff));
}

void vdi_journal_build_block_map(
    unsigned char* raw_map,
    const uint32_t* block_map,
    uint32_t blocks_in_image,
    uint32_t block_map_padded_bytes)
{
    uint32_t index;

    memset(raw_map, 0, block_map_padded_bytes);
    for (index = 0U; index < blocks_in_image; ++index) {
        vdi_journal_store_u32(
            raw_map + ((size_t)index * sizeof(uint32_t)),
            block_map[index]);
    }
}

void vdi_journal_build_move_records(
    unsigned char* raw_records,
    const vdi_transaction_plan* plan,
    const vdi_journal_layout* layout)
{
    uint32_t index;

    if (layout->data_offset > layout->moves_offset) {
        memset(
            raw_records,
            0,
            (size_t)(layout->data_offset - layout->moves_offset));
    }
    for (index = 0U; index < plan->move_count; ++index) {
        unsigned char* record =
            raw_records +
            ((size_t)index * (size_t)VDI_JOURNAL_MOVE_RECORD_SIZE);
        const vdi_move_record* move = &plan->moves[index];

        vdi_journal_store_u32(
            record + VDI_JOURNAL_MOVE_OFFSET_DST,
            move->dst_entry);
        vdi_journal_store_u32(
            record + VDI_JOURNAL_MOVE_OFFSET_SRC,
            move->src_entry);
        vdi_journal_store_u32(
            record + VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN,
            move->src_origin_entry);
        vdi_journal_store_u32(
            record + VDI_JOURNAL_MOVE_OFFSET_RESERVED,
            0U);
        vdi_journal_store_u64(
            record + VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET,
            layout->data_offset +
                ((uint64_t)index * layout->span_padded));
        vdi_journal_store_u64(
            record + VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH,
            (uint64_t)plan->total_block_span);
    }
}
