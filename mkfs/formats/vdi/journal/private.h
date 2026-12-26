#ifndef MKFS_JOURNAL_PRIVATE_H
#define MKFS_JOURNAL_PRIVATE_H

#include "../internal.h"
#include "journal.h"

#include <stdlib.h>
#include <string.h>

#define VDI_JOURNAL_ALIGNMENT UINT32_C(512)

/* Journal header field offsets. */
#define VDI_JOURNAL_HEADER_OFFSET_MAGIC 0U
#define VDI_JOURNAL_HEADER_OFFSET_VERSION 8U
#define VDI_JOURNAL_HEADER_OFFSET_HEADER_SIZE 12U
#define VDI_JOURNAL_HEADER_OFFSET_TOTAL_LENGTH 16U
#define VDI_JOURNAL_HEADER_OFFSET_CRC32 24U
#define VDI_JOURNAL_HEADER_OFFSET_FLAGS 28U
#define VDI_JOURNAL_HEADER_OFFSET_BLOCKS_IN_IMAGE 32U
#define VDI_JOURNAL_HEADER_OFFSET_TARGET_BLOCKS_ALLOCATED 36U
#define VDI_JOURNAL_HEADER_OFFSET_MOVE_COUNT 40U
#define VDI_JOURNAL_HEADER_OFFSET_BLOCK_SPAN 44U
#define VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_MAP_OFFSET 48U
#define VDI_JOURNAL_HEADER_OFFSET_TARGET_MAP_OFFSET 56U
#define VDI_JOURNAL_HEADER_OFFSET_MOVES_OFFSET 64U
#define VDI_JOURNAL_HEADER_OFFSET_DATA_OFFSET 72U
#define VDI_JOURNAL_HEADER_OFFSET_FINAL_HOST_SIZE 80U
#define VDI_JOURNAL_HEADER_OFFSET_JOURNAL_START 88U
#define VDI_JOURNAL_HEADER_OFFSET_ORIGINAL_HOST_SIZE 96U
#define VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_BYTES 104U
#define VDI_JOURNAL_HEADER_OFFSET_BLOCK_MAP_PADDED_BYTES 108U
#define VDI_JOURNAL_HEADER_OFFSET_TARGET_UUID 112U

/* Journal trailer field offsets. */
#define VDI_JOURNAL_TRAILER_OFFSET_MAGIC 0U
#define VDI_JOURNAL_TRAILER_OFFSET_VERSION 8U
#define VDI_JOURNAL_TRAILER_OFFSET_TRAILER_SIZE 12U
#define VDI_JOURNAL_TRAILER_OFFSET_JOURNAL_START 16U
#define VDI_JOURNAL_TRAILER_OFFSET_TOTAL_LENGTH 24U
#define VDI_JOURNAL_TRAILER_OFFSET_CRC32 32U

/* Journal version 2 appends two standalone 512 byte marker blocks after the
 * trailer: the apply marker (written only once the journal is durable and the
 * transaction is about to move data) and, after it, the journal start marker.
 * The start marker is written first and records where the journal begins, so
 * recovery can locate the journal even when the trailer never landed. */

/* Move record field offsets. */
#define VDI_JOURNAL_MOVE_OFFSET_DST 0U
#define VDI_JOURNAL_MOVE_OFFSET_SRC 4U
#define VDI_JOURNAL_MOVE_OFFSET_SRC_ORIGIN 8U
#define VDI_JOURNAL_MOVE_OFFSET_RESERVED 12U
#define VDI_JOURNAL_MOVE_OFFSET_DATA_OFFSET 16U
#define VDI_JOURNAL_MOVE_OFFSET_DATA_LENGTH 24U

typedef struct vdi_journal_layout {
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint64_t original_map_offset;
    uint64_t target_map_offset;
    uint64_t moves_offset;
    uint64_t data_offset;
    uint64_t data_end;
    uint64_t span_padded;
    uint64_t total_length;
} vdi_journal_layout;

extern const unsigned char vdi_journal_magic[8];
extern const unsigned char vdi_journal_end_magic[8];
extern const unsigned char vdi_journal_cleared_magic[8];
extern const unsigned char vdi_journal_apply_magic[8];
extern const unsigned char vdi_journal_start_magic[8];
void vdi_journal_store_u32(unsigned char* data, uint32_t value);
void vdi_journal_store_u64(unsigned char* data, uint64_t value);
uint64_t vdi_journal_load_u64(const unsigned char* data);
void vdi_journal_crc32_build_table(uint32_t table[256]);
uint32_t vdi_journal_crc32_update(
    uint32_t state,
    const unsigned char* data,
    size_t length,
    const uint32_t table[256]);
void vdi_journal_build_header(
    unsigned char* raw_header,
    const vdi_transaction_plan* plan,
    const vdi_journal_layout* layout,
    uint64_t journal_start,
    uint64_t final_host_size,
    uint32_t crc32);
void vdi_journal_build_trailer(
    unsigned char* raw_trailer,
    uint64_t journal_start,
    uint64_t total_length,
    uint32_t crc32);
void vdi_journal_build_marker(
    unsigned char* raw_marker,
    const unsigned char magic[8],
    uint64_t journal_start,
    uint64_t total_length);
void vdi_journal_build_block_map(
    unsigned char* raw_map,
    const uint32_t* block_map,
    uint32_t blocks_in_image,
    uint32_t block_map_padded_bytes);
void vdi_journal_build_move_records(
    unsigned char* raw_records,
    const vdi_transaction_plan* plan,
    const vdi_journal_layout* layout);
img_status vdi_journal_build_layout(
    const vdi_transaction_plan* plan,
    uint32_t block_map_bytes,
    uint32_t block_map_padded_bytes,
    vdi_journal_layout* layout);
img_status vdi_journal_validate_layout(
    const unsigned char* raw_header,
    const vdi_file_context* context,
    uint64_t total_length,
    uint32_t* crc32,
    vdi_journal_layout* layout);
img_status vdi_journal_clear(
    vdi_host* host,
    uint64_t journal_start,
    uint64_t total_length,
    uint64_t final_host_size);
img_status vdi_journal_write(
    vdi_file_context* context,
    vdi_transaction_plan* plan,
    const vdi_journal_layout* layout);

#endif
