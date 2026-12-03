#ifndef IMGFMT_VDI_INTERNAL_H
#define IMGFMT_VDI_INTERNAL_H

#include <img/img_file.h>
#include <img/img_io.h>
#include <img/img_status.h>
#include <imgfmt/imgfmt_vdi.h>

#include "probe.h"
#include "journal.h"

#include <stdint.h>

#define IMGFMT_VDI_SECTOR_SIZE UINT32_C(512)
#define IMGFMT_VDI_DEFAULT_BLOCK_SIZE UINT32_C(1048576)
#define IMGFMT_VDI_DATA_ALIGNMENT UINT32_C(1048576)
#define IMGFMT_VDI_HEADER_SIZE_UINT32 UINT32_C(400)
#define IMGFMT_VDI_VERSION_UINT32 UINT32_C(0x00010001)

#define IMGFMT_VDI_BLOCK_FREE UINT32_C(0xffffffff)
#define IMGFMT_VDI_BLOCK_ZERO UINT32_C(0xfffffffe)

uint32_t imgfmt_vdi_read_le32(const unsigned char* data);

#define IMGFMT_VDI_HEADER_OFFSET_HEADER_SIZE 0U
#define IMGFMT_VDI_HEADER_OFFSET_IMAGE_TYPE 4U
#define IMGFMT_VDI_HEADER_OFFSET_IMAGE_FLAGS 8U
#define IMGFMT_VDI_HEADER_OFFSET_DESCRIPTION 12U
#define IMGFMT_VDI_HEADER_OFFSET_OFFSET_BMAP 268U
#define IMGFMT_VDI_HEADER_OFFSET_OFFSET_DATA 272U
#define IMGFMT_VDI_HEADER_OFFSET_CYLINDERS 276U
#define IMGFMT_VDI_HEADER_OFFSET_HEADS 280U
#define IMGFMT_VDI_HEADER_OFFSET_SECTORS 284U
#define IMGFMT_VDI_HEADER_OFFSET_SECTOR_SIZE 288U
#define IMGFMT_VDI_HEADER_OFFSET_UNUSED1 292U
#define IMGFMT_VDI_HEADER_OFFSET_DISK_SIZE 296U
#define IMGFMT_VDI_HEADER_OFFSET_BLOCK_SIZE 304U
#define IMGFMT_VDI_HEADER_OFFSET_BLOCK_EXTRA 308U
#define IMGFMT_VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE 312U
#define IMGFMT_VDI_HEADER_OFFSET_BLOCKS_ALLOCATED 316U
#define IMGFMT_VDI_HEADER_OFFSET_UUID_IMAGE 320U
#define IMGFMT_VDI_HEADER_OFFSET_UUID_LAST_SNAP 336U
#define IMGFMT_VDI_HEADER_OFFSET_UUID_LINK 352U
#define IMGFMT_VDI_HEADER_OFFSET_UUID_PARENT 368U
#define IMGFMT_VDI_HEADER_OFFSET_LCHS_CYLINDERS 384U
#define IMGFMT_VDI_HEADER_OFFSET_LCHS_HEADS 388U
#define IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTORS 392U
#define IMGFMT_VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE 396U

typedef struct imgfmt_vdi_pre_header {
    char text[64];
    uint32_t signature;
    uint32_t version;
} imgfmt_vdi_pre_header;

typedef struct imgfmt_vdi_header {
    uint32_t header_size;
    uint32_t image_type;
    uint32_t image_flags;
    char description[256];
    uint32_t offset_bmap;
    uint32_t offset_data;
    uint32_t cylinders;
    uint32_t heads;
    uint32_t sectors;
    uint32_t sector_size;
    uint32_t unused1;
    uint64_t disk_size;
    uint32_t block_size;
    uint32_t block_extra;
    uint32_t blocks_in_image;
    uint32_t blocks_allocated;
    unsigned char uuid_image[16];
    unsigned char uuid_last_snap[16];
    unsigned char uuid_link[16];
    unsigned char uuid_parent[16];
    uint32_t lchs_cylinders;
    uint32_t lchs_heads;
    uint32_t lchs_sectors;
    uint32_t lchs_sector_size;
} imgfmt_vdi_header;

typedef struct imgfmt_vdi_file_context {
    img_io* host_io;
    imgfmt_vdi_pre_header pre_header;
    imgfmt_vdi_header header;
    uint32_t* block_map;
    unsigned char* allocated_entries;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t total_block_span;
    uint32_t next_block_entry;
    /* Set when a transaction failed after its journal became durable but
     * before it was cleared.  The in-memory view no longer matches the disk
     * image; further I/O must be refused until the image is reopened and the
     * journal is replayed. */
    int recovery_required;
} imgfmt_vdi_file_context;

int imgfmt_vdi_block_is_unallocated(uint32_t block_entry);
int imgfmt_vdi_is_supported_image_type(uint32_t image_type);
void imgfmt_vdi_zero_uuid(unsigned char* uuid);
int imgfmt_vdi_uuid_is_zero(const unsigned char* uuid);
void imgfmt_vdi_uuid_generate(unsigned char* uuid);
void imgfmt_vdi_mark_modified(imgfmt_vdi_file_context* context);

img_status imgfmt_vdi_load_header(img_io* host_io, imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_load_block_map(img_io* host_io, imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_store_pre_header(imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_store_header(imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_store_block_map(imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_sync(imgfmt_vdi_file_context* context);

img_status imgfmt_vdi_rebuild_allocation_state(imgfmt_vdi_file_context* context);
img_status imgfmt_vdi_block_map_data_end(
    const imgfmt_vdi_file_context* context,
    const uint32_t* block_map,
    unsigned char* allocated_entries,
    uint64_t* data_end);
img_status imgfmt_vdi_calculate_layout(
    uint64_t disk_size_bytes,
    uint32_t block_size,
    uint32_t block_extra,
    uint32_t data_alignment,
    uint32_t* blocks_in_image,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes,
    uint32_t* offset_bmap,
    uint32_t* offset_data,
    uint32_t* total_block_span);
img_status imgfmt_vdi_initialize_layout(
    imgfmt_vdi_file_context* context,
    const imgfmt_vdi_file_options* options);
uint64_t imgfmt_vdi_get_block_host_base(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry);
img_status imgfmt_vdi_resolve_block_read(
    const imgfmt_vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t* block_entry,
    uint64_t* host_offset);
img_status imgfmt_vdi_resolve_block_write(
    imgfmt_vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t* block_entry,
    uint64_t* host_offset);

img_status imgfmt_vdi_get_context(img_file* file, imgfmt_vdi_file_context** context);
img_status vdi_file_read_at(img_file* file, uint64_t offset, void* data, size_t length);
img_status vdi_file_write_at(img_file* file, uint64_t offset, const void* data, size_t length);
img_status vdi_file_fill_range(img_file* file, uint64_t offset, uint64_t length, uint8_t value);
img_status vdi_file_flush(img_file* file);
void vdi_file_close(img_file* file);

img_status imgfmt_vdi_build_reverse_block_map(
    const imgfmt_vdi_file_context* context,
    uint32_t* reverse_block_map);
img_status imgfmt_vdi_copy_host_range(
    img_io* host_io,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length);
img_status imgfmt_vdi_block_data_is_zero(
    const imgfmt_vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero);

#endif
