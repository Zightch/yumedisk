#include "internal.h"
#include "journal.h"

#include <stdlib.h>
#include <string.h>

#define IMGFMT_VDI_JOURNAL_ALIGNMENT UINT32_C(512)

/* Journal header field offsets. */
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MAGIC 0U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_VERSION 8U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE 12U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH 16U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_CRC32 24U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FLAGS 28U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE 32U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED 36U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT 40U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN 44U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET 48U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET 56U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET 64U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET 72U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE 80U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START 88U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE 96U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES 104U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES 108U
#define IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID 112U

/* Journal trailer field offsets. */
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC 0U
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_VERSION 8U
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE 12U
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START 16U
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH 24U
#define IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_CRC32 32U

/* Journal version 2 appends two standalone 512 byte marker blocks after the
 * trailer: the apply marker (written only once the journal is durable and the
 * transaction is about to move data) and, after it, the journal start marker.
 * The start marker is written first and records where the journal begins, so
 * recovery can locate the journal even when the trailer never landed. */

/* Move record field offsets. */
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DST 0U
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC 4U
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN 8U
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_RESERVED 12U
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET 16U
#define IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH 24U

static const unsigned char imgfmt_vdi_journal_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'R', 'N', '1'
};
static const unsigned char imgfmt_vdi_journal_end_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'E', 'N', 'D'
};
static const unsigned char imgfmt_vdi_journal_cleared_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'C', 'L', 'R'
};
static const unsigned char imgfmt_vdi_journal_apply_magic[8] = {
    'Y', 'D', 'V', 'I', 'A', 'P', 'P', 'L'
};
static const unsigned char imgfmt_vdi_journal_start_magic[8] = {
    'Y', 'D', 'V', 'I', 'J', 'S', 'T', 'R'
};

typedef struct imgfmt_vdi_journal_layout {
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint64_t original_map_offset;
    uint64_t target_map_offset;
    uint64_t moves_offset;
    uint64_t data_offset;
    uint64_t data_end;
    uint64_t span_padded;
    uint64_t total_length;
} imgfmt_vdi_journal_layout;

static void imgfmt_vdi_journal_store_u32(unsigned char* data, uint32_t value)
{
    data[0] = (unsigned char)(value & 0xffU);
    data[1] = (unsigned char)((value >> 8U) & 0xffU);
    data[2] = (unsigned char)((value >> 16U) & 0xffU);
    data[3] = (unsigned char)((value >> 24U) & 0xffU);
}

static void imgfmt_vdi_journal_store_u64(unsigned char* data, uint64_t value)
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

static uint64_t imgfmt_vdi_journal_load_u64(const unsigned char* data)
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

static uint64_t imgfmt_vdi_journal_align_u64(uint64_t value, uint64_t* aligned)
{
    if (value > (UINT64_MAX - (uint64_t)(IMGFMT_VDI_JOURNAL_ALIGNMENT - 1U))) {
        return 0U;
    }
    *aligned = (value + (uint64_t)(IMGFMT_VDI_JOURNAL_ALIGNMENT - 1U)) &
               ~((uint64_t)IMGFMT_VDI_JOURNAL_ALIGNMENT - 1U);
    return 1U;
}

static void imgfmt_vdi_journal_crc32_build_table(uint32_t table[256])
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

static uint32_t imgfmt_vdi_journal_crc32_update(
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

static img_status imgfmt_vdi_journal_build_layout(
    const imgfmt_vdi_transaction_plan* plan,
    uint32_t block_map_bytes,
    uint32_t block_map_padded_bytes,
    imgfmt_vdi_journal_layout* layout)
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
    if ((block_map_padded_bytes % IMGFMT_VDI_JOURNAL_ALIGNMENT) != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->block_map_bytes = block_map_bytes;
    layout->block_map_padded_bytes = block_map_padded_bytes;
    layout->original_map_offset = (uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE;
    layout->target_map_offset =
        layout->original_map_offset + (uint64_t)block_map_padded_bytes;
    layout->moves_offset =
        layout->target_map_offset + (uint64_t)block_map_padded_bytes;

    records_bytes = (uint64_t)plan->move_count *
                    (uint64_t)IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (imgfmt_vdi_journal_align_u64(records_bytes, &records_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (imgfmt_vdi_journal_align_u64(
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
        (UINT64_MAX - (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->total_length =
        layout->data_end + (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE;
    return IMG_STATUS_OK;
}

static void imgfmt_vdi_journal_build_header(
    unsigned char* raw_header,
    const imgfmt_vdi_transaction_plan* plan,
    const imgfmt_vdi_journal_layout* layout,
    uint64_t journal_start,
    uint64_t final_host_size,
    uint32_t crc32)
{
    memset(raw_header, 0, IMGFMT_VDI_JOURNAL_HEADER_SIZE);
    memcpy(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MAGIC,
        imgfmt_vdi_journal_magic,
        sizeof(imgfmt_vdi_journal_magic));
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_VERSION,
        IMGFMT_VDI_JOURNAL_VERSION);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE,
        IMGFMT_VDI_JOURNAL_HEADER_SIZE);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH,
        layout->total_length);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_CRC32,
        crc32);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FLAGS,
        0U);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE,
        plan->blocks_in_image);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED,
        plan->target_blocks_allocated);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT,
        plan->move_count);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN,
        plan->total_block_span);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET,
        layout->original_map_offset);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET,
        layout->target_map_offset);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET,
        layout->moves_offset);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET,
        layout->data_offset);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE,
        final_host_size);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START,
        journal_start);
    imgfmt_vdi_journal_store_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE,
        journal_start);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES,
        layout->block_map_bytes);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES,
        layout->block_map_padded_bytes);
    memcpy(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID,
        plan->target_uuid_last_snap,
        sizeof(plan->target_uuid_last_snap));
}

static void imgfmt_vdi_journal_build_trailer(
    unsigned char* raw_trailer,
    uint64_t journal_start,
    uint64_t total_length,
    uint32_t crc32)
{
    memset(raw_trailer, 0, IMGFMT_VDI_JOURNAL_TRAILER_SIZE);
    memcpy(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
        imgfmt_vdi_journal_end_magic,
        sizeof(imgfmt_vdi_journal_end_magic));
    imgfmt_vdi_journal_store_u32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_VERSION,
        IMGFMT_VDI_JOURNAL_VERSION);
    imgfmt_vdi_journal_store_u32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE,
        IMGFMT_VDI_JOURNAL_TRAILER_SIZE);
    imgfmt_vdi_journal_store_u64(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START,
        journal_start);
    imgfmt_vdi_journal_store_u64(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH,
        total_length);
    imgfmt_vdi_journal_store_u32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_CRC32,
        crc32);
}

static void imgfmt_vdi_journal_build_marker(
    unsigned char* raw_marker,
    const unsigned char magic[8],
    uint64_t journal_start,
    uint64_t total_length)
{
    uint32_t crc_table[256];
    uint32_t crc_state;

    memset(raw_marker, 0, IMGFMT_VDI_JOURNAL_MARKER_SIZE);
    memcpy(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_MAGIC,
        magic,
        8U);
    imgfmt_vdi_journal_store_u32(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_VERSION,
        IMGFMT_VDI_JOURNAL_VERSION);
    imgfmt_vdi_journal_store_u32(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_MARKER_SIZE,
        IMGFMT_VDI_JOURNAL_MARKER_SIZE);
    imgfmt_vdi_journal_store_u64(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_JOURNAL_START,
        journal_start);
    imgfmt_vdi_journal_store_u64(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_TOTAL_LENGTH,
        total_length);

    /* The CRC field itself is part of the covered range but is zero while
     * the checksum is computed, mirroring the journal header convention. */
    imgfmt_vdi_journal_crc32_build_table(crc_table);
    crc_state = imgfmt_vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_marker,
        (size_t)IMGFMT_VDI_JOURNAL_MARKER_CRC_BYTES,
        crc_table);
    imgfmt_vdi_journal_store_u32(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_CRC32,
        crc_state ^ UINT32_C(0xffffffff));
}

static img_status imgfmt_vdi_journal_write_marker(
    img_io* host_io,
    uint64_t marker_offset,
    const unsigned char magic[8],
    uint64_t journal_start,
    uint64_t total_length)
{
    unsigned char raw_marker[IMGFMT_VDI_JOURNAL_MARKER_SIZE];

    if (host_io == NULL) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if ((marker_offset > host_io->size_bytes) ||
        ((host_io->size_bytes - marker_offset) <
         (uint64_t)IMGFMT_VDI_JOURNAL_MARKER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    imgfmt_vdi_journal_build_marker(
        raw_marker,
        magic,
        journal_start,
        total_length);
    return img_io_write_at(
        host_io,
        marker_offset,
        raw_marker,
        sizeof(raw_marker));
}

static img_status imgfmt_vdi_journal_write_start_marker(
    img_io* host_io,
    uint64_t journal_start,
    uint64_t total_length)
{
    img_status status;

    if ((total_length > (UINT64_MAX - journal_start)) ||
        ((journal_start + total_length) >
         (UINT64_MAX - IMGFMT_VDI_JOURNAL_MARKER_TAIL_SIZE))) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    /* The start marker is the last block; the apply marker slot sits just
     * before it, directly after the trailer. */
    status = imgfmt_vdi_journal_write_marker(
        host_io,
        journal_start + total_length +
            (uint64_t)IMGFMT_VDI_JOURNAL_MARKER_SIZE,
        imgfmt_vdi_journal_start_magic,
        journal_start,
        total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(host_io);
}

static img_status imgfmt_vdi_journal_write_apply_marker(
    img_io* host_io,
    uint64_t journal_start,
    uint64_t total_length)
{
    img_status status;

    if (total_length > (UINT64_MAX - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = imgfmt_vdi_journal_write_marker(
        host_io,
        journal_start + total_length,
        imgfmt_vdi_journal_apply_magic,
        journal_start,
        total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(host_io);
}

static void imgfmt_vdi_journal_build_block_map(
    unsigned char* raw_map,
    const uint32_t* block_map,
    uint32_t blocks_in_image,
    uint32_t block_map_padded_bytes)
{
    uint32_t index;

    memset(raw_map, 0, block_map_padded_bytes);
    for (index = 0U; index < blocks_in_image; ++index) {
        imgfmt_vdi_journal_store_u32(
            raw_map + ((size_t)index * sizeof(uint32_t)),
            block_map[index]);
    }
}

static void imgfmt_vdi_journal_build_move_records(
    unsigned char* raw_records,
    const imgfmt_vdi_transaction_plan* plan,
    const imgfmt_vdi_journal_layout* layout)
{
    uint32_t index;

    memset(
        raw_records,
        0,
        (size_t)(layout->data_offset - layout->moves_offset));
    for (index = 0U; index < plan->move_count; ++index) {
        unsigned char* record =
            raw_records +
            ((size_t)index * (size_t)IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE);
        const imgfmt_vdi_move_record* move = &plan->moves[index];

        imgfmt_vdi_journal_store_u32(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DST,
            move->dst_entry);
        imgfmt_vdi_journal_store_u32(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC,
            move->src_entry);
        imgfmt_vdi_journal_store_u32(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN,
            move->src_origin_entry);
        imgfmt_vdi_journal_store_u32(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_RESERVED,
            0U);
        imgfmt_vdi_journal_store_u64(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET,
            layout->data_offset +
                ((uint64_t)index * layout->span_padded));
        imgfmt_vdi_journal_store_u64(
            record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH,
            (uint64_t)plan->total_block_span);
    }
}

static void imgfmt_vdi_journal_abort(
    imgfmt_vdi_file_context* context,
    uint64_t journal_start)
{
    if ((context == NULL) || (context->host_io == NULL)) {
        return;
    }
    if (journal_start < context->host_io->size_bytes) {
        /* No block was moved before the journal was durable, so dropping the
         * incomplete tail restores the pre-transaction image. */
        (void)img_io_resize(context->host_io, journal_start);
        (void)img_io_flush(context->host_io);
    }
}

static img_status imgfmt_vdi_journal_clear(
    img_io* host_io,
    uint64_t journal_start,
    uint64_t total_length,
    uint64_t final_host_size)
{
    unsigned char raw_trailer[IMGFMT_VDI_JOURNAL_TRAILER_SIZE];
    unsigned char zero_magic[8];
    img_status status;

    if ((host_io == NULL) || (total_length < (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    memset(zero_magic, 0, sizeof(zero_magic));
    memset(raw_trailer, 0, sizeof(raw_trailer));
    memcpy(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
        imgfmt_vdi_journal_cleared_magic,
        sizeof(imgfmt_vdi_journal_cleared_magic));
    imgfmt_vdi_journal_store_u32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_VERSION,
        IMGFMT_VDI_JOURNAL_VERSION);
    imgfmt_vdi_journal_store_u32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE,
        IMGFMT_VDI_JOURNAL_TRAILER_SIZE);
    imgfmt_vdi_journal_store_u64(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START,
        journal_start);
    imgfmt_vdi_journal_store_u64(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH,
        total_length);

    /* Mark the journal committed-cleared first: from this point on a crash
     * leaves a committed image with a harmless tail instead of a replayable
     * journal.  Only then drop the magic and shrink the file. */
    status = img_io_write_at(
        host_io,
        journal_start + total_length - (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE,
        raw_trailer,
        sizeof(raw_trailer));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = img_io_flush(host_io);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = img_io_write_at(host_io, journal_start, zero_magic, sizeof(zero_magic));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = img_io_flush(host_io);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    status = img_io_resize(host_io, final_host_size);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(host_io);
}

static img_status imgfmt_vdi_journal_write(
    imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan,
    const imgfmt_vdi_journal_layout* layout)
{
    unsigned char raw_header[IMGFMT_VDI_JOURNAL_HEADER_SIZE];
    unsigned char raw_trailer[IMGFMT_VDI_JOURNAL_TRAILER_SIZE];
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
        (context->host_io == NULL)) {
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
    journal_start = context->host_io->size_bytes;
    if (layout->total_length > (UINT64_MAX - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((journal_start + layout->total_length) >
        (UINT64_MAX - IMGFMT_VDI_JOURNAL_MARKER_TAIL_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    required_size = journal_start + layout->total_length +
        IMGFMT_VDI_JOURNAL_MARKER_TAIL_SIZE;

    records_bytes = (uint64_t)plan->move_count *
                    (uint64_t)IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (records_bytes > (uint64_t)SIZE_MAX) {
        return IMG_STATUS_NO_MEMORY;
    }
    raw_map = (unsigned char*)calloc(
        1U,
        (size_t)layout->block_map_padded_bytes);
    raw_records = (unsigned char*)calloc(
        1U,
        (size_t)(layout->data_offset - layout->moves_offset));
    if ((raw_map == NULL) || (raw_records == NULL)) {
        free(raw_map);
        free(raw_records);
        return IMG_STATUS_NO_MEMORY;
    }

    status = img_io_resize(context->host_io, required_size);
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
    status = imgfmt_vdi_journal_write_start_marker(
        context->host_io,
        journal_start,
        layout->total_length);
    if (status != IMG_STATUS_OK) {
        imgfmt_vdi_journal_abort(context, journal_start);
        free(raw_map);
        free(raw_records);
        return status;
    }

    imgfmt_vdi_journal_crc32_build_table(crc_table);
    crc_state = UINT32_C(0xffffffff);

    /* Journal header first with a zero CRC so the CRC covers a deterministic
     * byte image; it is rewritten once the payload CRC is known. */
    imgfmt_vdi_journal_build_header(
        raw_header,
        plan,
        layout,
        journal_start,
        final_host_size,
        0U);
    crc_state = imgfmt_vdi_journal_crc32_update(
        crc_state,
        raw_header,
        sizeof(raw_header),
        crc_table);
    status = img_io_write_at(
        context->host_io,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status == IMG_STATUS_OK) {
        imgfmt_vdi_journal_build_block_map(
            raw_map,
            context->block_map,
            plan->blocks_in_image,
            layout->block_map_padded_bytes);
        status = img_io_write_at(
            context->host_io,
            journal_start + layout->original_map_offset,
            raw_map,
            (size_t)layout->block_map_padded_bytes);
        crc_state = imgfmt_vdi_journal_crc32_update(
            crc_state,
            raw_map,
            (size_t)layout->block_map_padded_bytes,
            crc_table);
    }
    if (status == IMG_STATUS_OK) {
        imgfmt_vdi_journal_build_block_map(
            raw_map,
            plan->target_block_map,
            plan->blocks_in_image,
            layout->block_map_padded_bytes);
        status = img_io_write_at(
            context->host_io,
            journal_start + layout->target_map_offset,
            raw_map,
            (size_t)layout->block_map_padded_bytes);
        crc_state = imgfmt_vdi_journal_crc32_update(
            crc_state,
            raw_map,
            (size_t)layout->block_map_padded_bytes,
            crc_table);
    }
    if (status == IMG_STATUS_OK) {
        imgfmt_vdi_journal_build_move_records(raw_records, plan, layout);
        status = img_io_write_at(
            context->host_io,
            journal_start + layout->moves_offset,
            raw_records,
            (size_t)(layout->data_offset - layout->moves_offset));
        crc_state = imgfmt_vdi_journal_crc32_update(
            crc_state,
            raw_records,
            (size_t)(layout->data_offset - layout->moves_offset),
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
        source_offset = imgfmt_vdi_get_block_host_base(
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
            status = img_io_read_at(
                context->host_io,
                source_offset + copied,
                buffer,
                chunk_size);
            if (status != IMG_STATUS_OK) {
                break;
            }
            status = img_io_write_at(
                context->host_io,
                destination_offset + copied,
                buffer,
                chunk_size);
            if (status != IMG_STATUS_OK) {
                break;
            }
            crc_state = imgfmt_vdi_journal_crc32_update(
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
        imgfmt_vdi_journal_abort(context, journal_start);
        return status;
    }

    crc32 = crc_state ^ UINT32_C(0xffffffff);
    imgfmt_vdi_journal_build_header(
        raw_header,
        plan,
        layout,
        journal_start,
        final_host_size,
        crc32);
    status = img_io_write_at(
        context->host_io,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status == IMG_STATUS_OK) {
        imgfmt_vdi_journal_build_trailer(
            raw_trailer,
            journal_start,
            layout->total_length,
            crc32);
        status = img_io_write_at(
            context->host_io,
            journal_start + layout->total_length -
                (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE,
            raw_trailer,
            sizeof(raw_trailer));
    }
    if (status == IMG_STATUS_OK) {
        status = img_io_flush(context->host_io);
    }
    if (status != IMG_STATUS_OK) {
        imgfmt_vdi_journal_abort(context, journal_start);
        return status;
    }

    /* The journal is durable but no block has been moved yet.  Persist an
     * explicit marker so recovery can tell "journal written, apply not
     * started" (roll back to journal_start) from "apply started" (replay).
     * A failure here keeps the journal on disk; reopening rolls it back. */
    status = imgfmt_vdi_journal_write_apply_marker(
        context->host_io,
        journal_start,
        layout->total_length);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }

    plan->journal_written = 1;
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_transaction_begin(
    imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan)
{
    imgfmt_vdi_journal_layout layout;
    img_status status;

    if ((context == NULL) || (plan == NULL) || (context->host_io == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->blocks_in_image != context->header.blocks_in_image) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (plan->total_block_span != context->total_block_span) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    status = imgfmt_vdi_journal_build_layout(
        plan,
        context->block_map_bytes,
        context->block_map_padded_bytes,
        &layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return imgfmt_vdi_journal_write(context, plan, &layout);
}

img_status imgfmt_vdi_transaction_apply_moves(
    imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan)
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
        const imgfmt_vdi_move_record* move = &plan->moves[index];
        img_status status;

        if ((move->dst_entry >= plan->blocks_in_image) ||
            (move->src_entry >= plan->blocks_in_image)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        status = imgfmt_vdi_copy_host_range(
            context->host_io,
            imgfmt_vdi_get_block_host_base(context, move->dst_entry),
            imgfmt_vdi_get_block_host_base(context, move->src_entry),
            (uint64_t)plan->total_block_span);
        if (status != IMG_STATUS_OK) {
            return status;
        }
    }
    return IMG_STATUS_OK;
}

img_status imgfmt_vdi_transaction_commit(
    imgfmt_vdi_file_context* context,
    imgfmt_vdi_transaction_plan* plan)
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
        context->header.uuid_last_snap,
        plan->target_uuid_last_snap,
        sizeof(context->header.uuid_last_snap));

    status = imgfmt_vdi_store_block_map(context);
    if (status == IMG_STATUS_OK) {
        status = imgfmt_vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = img_io_flush(context->host_io);
    }
    if (status != IMG_STATUS_OK) {
        /* The journal stays on disk; reopening the image replays it. */
        context->recovery_required = 1;
        return status;
    }

    /* Only after the new map and header are durable is it safe to drop the
     * journal and shrink the host file. */
    status = imgfmt_vdi_journal_clear(
        context->host_io,
        plan->journal_start,
        plan->journal_length,
        plan->final_host_size);
    if (status != IMG_STATUS_OK) {
        context->recovery_required = 1;
        return status;
    }

    status = imgfmt_vdi_rebuild_allocation_state(context);
    if (status != IMG_STATUS_OK) {
        /* The committed map cannot be loaded back into a usable context; do
         * not let callers keep writing through a half-initialized state. */
        context->recovery_required = 1;
    }
    return status;
}

static img_status imgfmt_vdi_journal_validate_layout(
    const unsigned char* raw_header,
    const imgfmt_vdi_file_context* context,
    uint64_t total_length,
    uint32_t* crc32,
    imgfmt_vdi_journal_layout* layout)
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
    blocks_in_image = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE);
    target_blocks_allocated = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED);
    move_count = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT);
    span = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN);
    block_map_bytes = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES);
    block_map_padded_bytes = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES);

    if (imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH) !=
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
        ((block_map_padded_bytes % IMGFMT_VDI_JOURNAL_ALIGNMENT) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (block_map_bytes > block_map_padded_bytes) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    memset(layout, 0, sizeof(*layout));
    layout->block_map_bytes = block_map_bytes;
    layout->block_map_padded_bytes = block_map_padded_bytes;
    layout->original_map_offset =
        imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET);
    layout->target_map_offset =
        imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET);
    layout->moves_offset =
        imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET);
    layout->data_offset =
        imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET);

    if (layout->original_map_offset !=
        (uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE) {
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
                    (uint64_t)IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE;
    if (imgfmt_vdi_journal_align_u64(records_bytes, &records_padded) == 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (layout->data_offset != layout->moves_offset + records_padded) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (imgfmt_vdi_journal_align_u64(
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
        (UINT64_MAX - (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    expected_data_end = total_length -
        (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE;
    if (layout->data_end != expected_data_end) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    layout->total_length = total_length;

    *crc32 = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_CRC32);
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_journal_validate_crc(
    img_io* host_io,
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

    if ((host_io == NULL) || (raw_header == NULL) ||
        (total_length < (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    imgfmt_vdi_journal_crc32_build_table(crc_table);
    imgfmt_vdi_journal_store_u32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_CRC32,
        0U);
    crc_state = imgfmt_vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_header,
        (size_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE,
        crc_table);

    offset = journal_start + (uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE;
    remaining = total_length -
        (uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE -
        (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = img_io_read_at(host_io, offset, buffer, chunk_size);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        crc_state = imgfmt_vdi_journal_crc32_update(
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

static img_status imgfmt_vdi_journal_read_target_map(
    img_io* host_io,
    uint64_t map_offset,
    const imgfmt_vdi_journal_layout* layout,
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

    if ((host_io == NULL) || (layout == NULL) ||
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

    status = img_io_read_at(
        host_io,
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
        uint32_t entry = imgfmt_vdi_read_le32(
            raw_map + ((size_t)index * sizeof(uint32_t)));

        if (imgfmt_vdi_block_is_unallocated(entry)) {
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

static img_status imgfmt_vdi_journal_rollback(
    img_io* host_io,
    uint64_t journal_start)
{
    img_status status;

    if ((host_io == NULL) || (journal_start > host_io->size_bytes)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    /* No block was moved before the journal (and its apply marker) became
     * durable, so dropping the uncommitted tail restores the original image.
     * This is idempotent: after the truncation the file is back at the size
     * the on-disk header describes. */
    status = img_io_resize(host_io, journal_start);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    return img_io_flush(host_io);
}

/* A marker block has three observable states.  A torn one-block write can
 * leave either the full magic with bad fields/CRC, or only a leading prefix
 * of the magic followed by zeros; both are half-written (uncommitted) markers
 * rather than complete records that must be rejected. */
typedef enum imgfmt_vdi_journal_marker_state {
    IMGFMT_VDI_JOURNAL_MARKER_ABSENT = 0,
    IMGFMT_VDI_JOURNAL_MARKER_VALID = 1,
    IMGFMT_VDI_JOURNAL_MARKER_PARTIAL = 2
} imgfmt_vdi_journal_marker_state;

/* A marker slot is a torn magic write when the bytes already on the medium are
 * a non-empty prefix of the marker magic and every remaining byte is still
 * zero.  The zero tail is what separates a write interrupted inside the magic
 * from foreign garbage: a marker slot is zero when first used, so an
 * interrupted one-block write can only have written a prefix.  An all-zero
 * slot (empty prefix) is the ABSENT state, and a fully matching magic is
 * classified by the field and CRC checks, so only shorter prefix lengths
 * qualify here. */
static int imgfmt_vdi_journal_slot_is_magic_prefix(
    const unsigned char raw_marker[IMGFMT_VDI_JOURNAL_MARKER_SIZE],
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
         index < (size_t)IMGFMT_VDI_JOURNAL_MARKER_SIZE;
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
static img_status imgfmt_vdi_journal_read_marker(
    img_io* host_io,
    uint64_t marker_offset,
    const unsigned char magic[8],
    imgfmt_vdi_journal_marker_state* state_out,
    uint64_t* journal_start_out,
    uint64_t* total_length_out)
{
    unsigned char raw_marker[IMGFMT_VDI_JOURNAL_MARKER_SIZE];
    uint32_t crc_table[256];
    uint32_t crc_state;
    uint32_t stored_crc32;
    uint64_t journal_start;
    uint64_t total_length;
    img_status status;

    if ((host_io == NULL) || (magic == NULL) || (state_out == NULL) ||
        (journal_start_out == NULL) || (total_length_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *state_out = IMGFMT_VDI_JOURNAL_MARKER_ABSENT;
    status = img_io_read_at(
        host_io,
        marker_offset,
        raw_marker,
        sizeof(raw_marker));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (memcmp(
            raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_MAGIC,
            magic,
            8U) != 0) {
        /* The magic is not complete.  If what was written is exactly a prefix
         * of it and the untouched rest is still zero, the one-block marker
         * write was interrupted inside the magic: that is an uncommitted
         * marker, not an absent one.  Any other non-zero content is foreign
         * garbage and stays ABSENT so the caller rejects it. */
        if (imgfmt_vdi_journal_slot_is_magic_prefix(raw_marker, magic) != 0) {
            *state_out = IMGFMT_VDI_JOURNAL_MARKER_PARTIAL;
        }
        return IMG_STATUS_OK;
    }

    /* The magic matched.  Fields or CRC that do not validate mean the marker
     * write did not complete, so it is not committed.  No block moves before
     * the apply marker is durable, and the start marker is written before the
     * journal header, so both states can be treated as "marker absent" by the
     * caller without guessing at a half-applied transaction. */
    if ((imgfmt_vdi_read_le32(
             raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_VERSION) !=
         IMGFMT_VDI_JOURNAL_VERSION) ||
        (imgfmt_vdi_read_le32(
             raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_MARKER_SIZE) !=
         IMGFMT_VDI_JOURNAL_MARKER_SIZE)) {
        *state_out = IMGFMT_VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }
    journal_start = imgfmt_vdi_journal_load_u64(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_JOURNAL_START);
    total_length = imgfmt_vdi_journal_load_u64(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_TOTAL_LENGTH);
    if (total_length > (UINT64_MAX - journal_start)) {
        *state_out = IMGFMT_VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }
    if (total_length <
        ((uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE +
         (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        *state_out = IMGFMT_VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }

    stored_crc32 = imgfmt_vdi_read_le32(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_CRC32);
    imgfmt_vdi_journal_store_u32(
        raw_marker + IMGFMT_VDI_JOURNAL_MARKER_OFFSET_CRC32,
        0U);
    imgfmt_vdi_journal_crc32_build_table(crc_table);
    crc_state = imgfmt_vdi_journal_crc32_update(
        UINT32_C(0xffffffff),
        raw_marker,
        (size_t)IMGFMT_VDI_JOURNAL_MARKER_CRC_BYTES,
        crc_table);
    if ((crc_state ^ UINT32_C(0xffffffff)) != stored_crc32) {
        *state_out = IMGFMT_VDI_JOURNAL_MARKER_PARTIAL;
        return IMG_STATUS_OK;
    }

    *state_out = IMGFMT_VDI_JOURNAL_MARKER_VALID;
    *journal_start_out = journal_start;
    *total_length_out = total_length;
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_journal_marker_slot_is_empty(
    img_io* host_io,
    uint64_t marker_offset,
    int* empty)
{
    unsigned char raw_marker[IMGFMT_VDI_JOURNAL_MARKER_SIZE];
    size_t index;
    img_status status;

    if ((host_io == NULL) || (empty == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = img_io_read_at(
        host_io,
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

/* Report whether every byte in [offset, host_io->size_bytes) is zero.  The
 * scan stops at the first non-zero byte. */
static img_status imgfmt_vdi_journal_tail_is_zero(
    img_io* host_io,
    uint64_t offset,
    int* all_zero)
{
    unsigned char buffer[64U * 1024U];
    uint64_t remaining;

    if ((host_io == NULL) || (all_zero == NULL) ||
        (offset > host_io->size_bytes)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    *all_zero = 1;
    remaining = host_io->size_bytes - offset;
    while (remaining > 0U) {
        size_t chunk_size = sizeof(buffer);
        size_t index;
        img_status status;

        if ((uint64_t)chunk_size > remaining) {
            chunk_size = (size_t)remaining;
        }
        status = img_io_read_at(host_io, offset, buffer, chunk_size);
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
static img_status imgfmt_vdi_journal_read_block_map_entries(
    img_io* host_io,
    const imgfmt_vdi_file_context* context,
    uint32_t** block_map_out)
{
    unsigned char buffer[64U * 1024U];
    uint32_t* block_map;
    uint32_t blocks_in_image;
    uint32_t index;
    uint64_t offset;
    img_status status;

    if ((host_io == NULL) || (context == NULL) || (block_map_out == NULL)) {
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
        status = img_io_read_at(host_io, offset, buffer, bytes);
        if (status != IMG_STATUS_OK) {
            free(block_map);
            return status;
        }
        for (entry_index = 0U; entry_index < entries; ++entry_index) {
            block_map[index + entry_index] = imgfmt_vdi_read_le32(
                buffer + ((size_t)entry_index * sizeof(uint32_t)));
        }
        index += entries;
        offset += (uint64_t)bytes;
    }

    *block_map_out = block_map;
    return IMG_STATUS_OK;
}

static img_status imgfmt_vdi_journal_data_region_end(
    img_io* host_io,
    const imgfmt_vdi_file_context* context,
    uint64_t* data_end_out)
{
    uint32_t* block_map = NULL;
    unsigned char* used = NULL;
    img_status status;

    if ((host_io == NULL) || (context == NULL) || (data_end_out == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    status = imgfmt_vdi_journal_read_block_map_entries(
        host_io,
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
    status = imgfmt_vdi_block_map_data_end(
        context,
        block_map,
        used,
        data_end_out);
    free(used);
    free(block_map);
    return status;
}

img_status imgfmt_vdi_recover_journal(
    img_io* host_io,
    imgfmt_vdi_file_context* context)
{
    unsigned char raw_trailer[IMGFMT_VDI_JOURNAL_TRAILER_SIZE];
    unsigned char raw_header[IMGFMT_VDI_JOURNAL_HEADER_SIZE];
    imgfmt_vdi_journal_layout layout;
    unsigned char* raw_map = NULL;
    unsigned char* used = NULL;
    imgfmt_vdi_journal_marker_state start_marker_state;
    imgfmt_vdi_journal_marker_state apply_marker_state;
    uint64_t expected_end;
    uint64_t file_size;
    uint64_t journal_start;
    uint64_t total_length;
    uint64_t final_host_size;
    uint64_t marker_journal_start;
    uint64_t marker_total_length;
    uint64_t trailer_offset;
    uint32_t target_blocks_allocated;
    uint32_t move_count;
    uint32_t trailer_crc32;
    uint32_t header_crc32;
    uint32_t trailer_version;
    uint32_t header_version;
    uint32_t index;
    int apply_marker;
    int roll_forward;
    int v2_journal;
    int tail_zero;
    int has_expected_end;
    int slot_empty;
    img_status status;

    if ((host_io == NULL) || (context == NULL)) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }
    if (context->header.image_type != IMGFMT_VDI_IMAGE_TYPE_DYNAMIC) {
        /* Only dynamic images move block data; a fixed image never carries a
         * journal. */
        if (host_io->size_bytes ==
            (uint64_t)context->header.offset_data +
                ((uint64_t)context->header.blocks_in_image *
                 (uint64_t)context->total_block_span)) {
            return IMG_STATUS_OK;
        }
        return IMG_STATUS_LAYOUT_ERROR;
    }

    file_size = host_io->size_bytes;
    expected_end = 0U;
    journal_start = 0U;
    total_length = 0U;
    marker_journal_start = 0U;
    marker_total_length = 0U;
    apply_marker = 0;
    roll_forward = 0;
    v2_journal = 0;
    has_expected_end = 0;
    slot_empty = 0;
    if (file_size < (uint64_t)context->header.offset_data) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    /* Version 2 journals end with a start marker that records where the
     * journal begins, even when the trailer never landed. */
    status = imgfmt_vdi_journal_read_marker(
        host_io,
        file_size - (uint64_t)IMGFMT_VDI_JOURNAL_MARKER_SIZE,
        imgfmt_vdi_journal_start_magic,
        &start_marker_state,
        &journal_start,
        &total_length);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    if (start_marker_state == IMGFMT_VDI_JOURNAL_MARKER_VALID) {
        v2_journal = 1;
        if ((journal_start < (uint64_t)context->header.offset_data) ||
            (journal_start > file_size) ||
            (total_length > (file_size - journal_start)) ||
            ((file_size - journal_start - total_length) !=
             IMGFMT_VDI_JOURNAL_MARKER_TAIL_SIZE)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        trailer_offset = journal_start + total_length -
            (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE;
        status = img_io_read_at(
            host_io,
            trailer_offset,
            raw_trailer,
            sizeof(raw_trailer));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                imgfmt_vdi_journal_cleared_magic,
                sizeof(imgfmt_vdi_journal_cleared_magic)) == 0) {
            /* The commit step writes the cleared trailer before dropping
             * the header magic, so this is a completed transaction whose
             * final truncation was interrupted.  The magic alone is the
             * authoritative signal: the committed map/header were already
             * flushed, and the start marker above bounds the tail. */
            return IMG_STATUS_OK;
        }

        status = imgfmt_vdi_journal_read_marker(
            host_io,
            journal_start + total_length,
            imgfmt_vdi_journal_apply_magic,
            &apply_marker_state,
            &marker_journal_start,
            &marker_total_length);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (apply_marker_state == IMGFMT_VDI_JOURNAL_MARKER_VALID) {
            if ((marker_journal_start != journal_start) ||
                (marker_total_length != total_length)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            apply_marker = 1;
        } else if (apply_marker_state == IMGFMT_VDI_JOURNAL_MARKER_ABSENT) {
            status = imgfmt_vdi_journal_marker_slot_is_empty(
                host_io,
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
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                imgfmt_vdi_journal_end_magic,
                sizeof(imgfmt_vdi_journal_end_magic)) != 0) {
            /* No valid trailer: the payload or trailer write was
             * interrupted.  If any apply marker (committed or torn) exists
             * the transaction may have started, so this is corruption and
             * must not be rolled back.  Otherwise the start marker proves the
             * data region is untouched and the tail can be dropped. */
            if ((apply_marker != 0) ||
                (apply_marker_state != IMGFMT_VDI_JOURNAL_MARKER_ABSENT) ||
                (slot_empty == 0)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            return imgfmt_vdi_journal_rollback(host_io, journal_start);
        }
        if ((imgfmt_vdi_read_le32(
                 raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_VERSION) !=
             IMGFMT_VDI_JOURNAL_VERSION) ||
            (imgfmt_vdi_read_le32(
                 raw_trailer +
                 IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE) !=
             IMGFMT_VDI_JOURNAL_TRAILER_SIZE) ||
            (imgfmt_vdi_journal_load_u64(
                 raw_trailer +
                 IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START) !=
             journal_start) ||
            (imgfmt_vdi_journal_load_u64(
                 raw_trailer +
                 IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH) !=
             total_length)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if ((apply_marker == 0) &&
            (apply_marker_state == IMGFMT_VDI_JOURNAL_MARKER_ABSENT) &&
            (slot_empty == 0)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        trailer_version = IMGFMT_VDI_JOURNAL_VERSION;
        roll_forward = apply_marker;
    } else if (start_marker_state == IMGFMT_VDI_JOURNAL_MARKER_PARTIAL) {
        /* The start marker is written before the journal header and before
         * any block moves, so a half-written start marker (magic complete but
         * fields/CRC bad, or only a prefix of the magic followed by zeros)
         * proves this is an uncommitted tail extension.  Drop it back to the
         * data end computed from the block map; a torn marker is not a
         * complete journal record and must not make the image unopenable.
         * The extent routine also validates the block map, so an invalid map
         * is rejected before the file is touched. */
        status = imgfmt_vdi_journal_data_region_end(
            host_io,
            context,
            &expected_end);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (file_size < expected_end) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        return imgfmt_vdi_journal_rollback(host_io, expected_end);
    } else {
        /* Neither a start marker nor a trailer. */
        status = imgfmt_vdi_journal_data_region_end(
            host_io,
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
            (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE) {
            /* A tail too small to hold even a cleared marker cannot be ours;
             * do not guess, the image layout is not what the header
             * describes. */
            return IMG_STATUS_LAYOUT_ERROR;
        }

        status = img_io_read_at(
            host_io,
            file_size - (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE,
            raw_trailer,
            sizeof(raw_trailer));
        if (status != IMG_STATUS_OK) {
            return status;
        }
        if (memcmp(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                imgfmt_vdi_journal_cleared_magic,
                sizeof(imgfmt_vdi_journal_cleared_magic)) == 0) {
            /* Commit completed, only the truncation to the final size was
             * interrupted.  The committed map/header are authoritative; the
             * cleared magic is the commit signal even if the rest of the
             * trailer write was torn. */
            return IMG_STATUS_OK;
        }
        if (memcmp(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_MAGIC,
                imgfmt_vdi_journal_end_magic,
                sizeof(imgfmt_vdi_journal_end_magic)) == 0) {
            /* Legacy version 1 journal (no markers).  Replay exactly as
             * before, so an interrupted apply still rolls forward. */
            trailer_version = imgfmt_vdi_read_le32(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_VERSION);
            if (trailer_version != IMGFMT_VDI_JOURNAL_VERSION_LEGACY) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if (imgfmt_vdi_read_le32(
                    raw_trailer +
                    IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE) !=
                IMGFMT_VDI_JOURNAL_TRAILER_SIZE) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            journal_start = imgfmt_vdi_journal_load_u64(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START);
            total_length = imgfmt_vdi_journal_load_u64(
                raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH);
            roll_forward = 1;
        } else {
            /* One crash window leaves exactly this state:
             * imgfmt_vdi_journal_write() calls img_io_resize() to extend the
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
            status = imgfmt_vdi_journal_tail_is_zero(
                host_io,
                expected_end,
                &tail_zero);
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (tail_zero != 0) {
                return imgfmt_vdi_journal_rollback(host_io, expected_end);
            }

            /* Otherwise only a legacy journal write interrupted before its
             * trailer can be rolled back, and only when its header sits
             * exactly at the old data end. */
            status = img_io_read_at(
                host_io,
                expected_end,
                raw_header,
                sizeof(raw_header));
            if (status != IMG_STATUS_OK) {
                return status;
            }
            if (memcmp(
                    raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MAGIC,
                    imgfmt_vdi_journal_magic,
                    sizeof(imgfmt_vdi_journal_magic)) != 0) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            header_version = imgfmt_vdi_read_le32(
                raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_VERSION);
            /* Only a legacy (version 1) journal can reach this state: its
             * header is written before any marker exists.  A version 2
             * journal writes and flushes its start marker before the header,
             * so a version 2 header with no valid start marker is a damaged
             * image and must be rejected rather than rolled back. */
            if (header_version != IMGFMT_VDI_JOURNAL_VERSION_LEGACY) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            if ((imgfmt_vdi_read_le32(
                     raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE) !=
                 IMGFMT_VDI_JOURNAL_HEADER_SIZE) ||
                (imgfmt_vdi_read_le32(
                     raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FLAGS) != 0U) ||
                (imgfmt_vdi_journal_load_u64(
                     raw_header +
                     IMGFMT_VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START) !=
                 expected_end) ||
                (imgfmt_vdi_journal_load_u64(
                     raw_header +
                     IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE) !=
                 expected_end)) {
                return IMG_STATUS_LAYOUT_ERROR;
            }
            return imgfmt_vdi_journal_rollback(host_io, expected_end);
        }
    }

    if (journal_start > file_size) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((has_expected_end != 0) && (journal_start < expected_end)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (v2_journal != 0) {
        if ((total_length > (file_size - journal_start)) ||
            ((file_size - journal_start - total_length) !=
             IMGFMT_VDI_JOURNAL_MARKER_TAIL_SIZE)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
    } else if (total_length != (file_size - journal_start)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (total_length <
        ((uint64_t)IMGFMT_VDI_JOURNAL_HEADER_SIZE +
         (uint64_t)IMGFMT_VDI_JOURNAL_TRAILER_SIZE)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    trailer_crc32 = imgfmt_vdi_read_le32(
        raw_trailer + IMGFMT_VDI_JOURNAL_TRAILER_OFFSET_CRC32);

    status = img_io_read_at(
        host_io,
        journal_start,
        raw_header,
        sizeof(raw_header));
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (memcmp(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MAGIC,
            imgfmt_vdi_journal_magic,
            sizeof(imgfmt_vdi_journal_magic)) != 0) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if ((imgfmt_vdi_read_le32(
             raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_VERSION) !=
         trailer_version) ||
        (imgfmt_vdi_read_le32(
             raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE) !=
         IMGFMT_VDI_JOURNAL_HEADER_SIZE) ||
        (imgfmt_vdi_read_le32(
             raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FLAGS) != 0U)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START) !=
        journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (imgfmt_vdi_journal_load_u64(
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE) !=
        journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    header_crc32 = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_CRC32);
    if (header_crc32 != trailer_crc32) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    status = imgfmt_vdi_journal_validate_layout(
        raw_header,
        context,
        total_length,
        &header_crc32,
        &layout);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    target_blocks_allocated = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED);
    move_count = imgfmt_vdi_read_le32(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT);
    final_host_size = imgfmt_vdi_journal_load_u64(
        raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE);
    if (final_host_size !=
        (uint64_t)context->header.offset_data +
            ((uint64_t)target_blocks_allocated *
             (uint64_t)context->total_block_span)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    if (final_host_size > journal_start) {
        return IMG_STATUS_LAYOUT_ERROR;
    }

    status = imgfmt_vdi_journal_validate_crc(
        host_io,
        journal_start,
        total_length,
        header_crc32,
        raw_header);
    if (status != IMG_STATUS_OK) {
        return status;
    }

    status = imgfmt_vdi_journal_read_target_map(
        host_io,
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
        unsigned char raw_record[IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE];
        uint32_t dst_entry;
        uint32_t src_entry;
        uint32_t src_origin_entry;
        uint64_t data_offset;
        uint64_t data_length;

        status = img_io_read_at(
            host_io,
            journal_start + layout.moves_offset +
                ((uint64_t)index * (uint64_t)IMGFMT_VDI_JOURNAL_MOVE_RECORD_SIZE),
            raw_record,
            sizeof(raw_record));
        if (status != IMG_STATUS_OK) {
            break;
        }
        dst_entry = imgfmt_vdi_read_le32(
            raw_record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DST);
        src_entry = imgfmt_vdi_read_le32(
            raw_record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC);
        src_origin_entry = imgfmt_vdi_read_le32(
            raw_record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN);
        data_offset = imgfmt_vdi_journal_load_u64(
            raw_record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET);
        data_length = imgfmt_vdi_journal_load_u64(
            raw_record + IMGFMT_VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH);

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
        status = imgfmt_vdi_copy_host_range(
            host_io,
            imgfmt_vdi_get_block_host_base(context, dst_entry),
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
        return imgfmt_vdi_journal_rollback(host_io, journal_start);
    }

    if (status == IMG_STATUS_OK) {
        status = img_io_write_at(
            host_io,
            context->header.offset_bmap,
            raw_map,
            (size_t)layout.block_map_padded_bytes);
    }
    if (status == IMG_STATUS_OK) {
        context->header.blocks_allocated = target_blocks_allocated;
        memcpy(
            context->header.uuid_last_snap,
            raw_header + IMGFMT_VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID,
            sizeof(context->header.uuid_last_snap));
        status = imgfmt_vdi_store_header(context);
    }
    if (status == IMG_STATUS_OK) {
        status = img_io_flush(host_io);
    }
    if (status == IMG_STATUS_OK) {
        status = imgfmt_vdi_journal_clear(
            host_io,
            journal_start,
            total_length,
            final_host_size);
    }

    free(raw_map);
    free(used);
    return status;
}
