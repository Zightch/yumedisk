#ifndef VDI_INTERNAL_H
#define VDI_INTERNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_instance.h>
#include <img/img_status.h>

#include "../common/plugin_sync.h"
#include "host.h"
#include "journal/journal.h"
#include "vdi_api.h"

#include <stdint.h>

#define VDI_PRE_HEADER_SIZE 72U
#define VDI_PRE_HEADER_SIGNATURE_OFFSET 64U
#define VDI_PRE_HEADER_VERSION_OFFSET 68U
#define VDI_SIGNATURE UINT32_C(0xBEDA107F)
#define VDI_FILE_INFO "<<< Oracle VirtualBox Disk Image >>>\n"

#define VDI_SECTOR_SIZE UINT32_C(512)
#define VDI_DEFAULT_BLOCK_SIZE UINT32_C(1048576)
#define VDI_BLOCK_SIZE_MIN UINT32_C(131072)
#define VDI_BLOCK_SIZE_MAX UINT32_C(134217728)
#define VDI_CREATE_BLOCK_SIZE_MIN UINT32_C(524288)
#define VDI_CREATE_BLOCK_SIZE_MAX UINT32_C(8388608)
#define VDI_DATA_ALIGNMENT UINT32_C(1048576)
#define VDI_HEADER_SIZE_LEGACY UINT32_C(384)
#define VDI_HEADER_SIZE_UINT32 UINT32_C(400)
#define VDI_VERSION_UINT32 UINT32_C(0x00010001)
#define VDI_CONTEXT_MAGIC UINT32_C(0x56444931)

#define VDI_BLOCK_FREE UINT32_C(0xffffffff)
#define VDI_BLOCK_ZERO UINT32_C(0xfffffffe)

uint32_t vdi_read_le32(const unsigned char* data);
uint64_t vdi_read_le64(const unsigned char* data);
void vdi_write_le32(unsigned char* data, uint32_t value);
void vdi_write_le64(unsigned char* data, uint64_t value);

/* Official VDI header field offsets (relative to the header start). */
#define VDI_HEADER_OFFSET_HEADER_SIZE 0U
#define VDI_HEADER_OFFSET_IMAGE_TYPE 4U
#define VDI_HEADER_OFFSET_IMAGE_FLAGS 8U
#define VDI_HEADER_OFFSET_DESCRIPTION 12U
#define VDI_HEADER_OFFSET_OFFSET_BMAP 268U
#define VDI_HEADER_OFFSET_OFFSET_DATA 272U
#define VDI_HEADER_OFFSET_CYLINDERS 276U
#define VDI_HEADER_OFFSET_HEADS 280U
#define VDI_HEADER_OFFSET_SECTORS 284U
#define VDI_HEADER_OFFSET_SECTOR_SIZE 288U
#define VDI_HEADER_OFFSET_UNUSED1 292U
#define VDI_HEADER_OFFSET_DISK_SIZE 296U
#define VDI_HEADER_OFFSET_BLOCK_SIZE 304U
#define VDI_HEADER_OFFSET_BLOCK_EXTRA 308U
#define VDI_HEADER_OFFSET_BLOCKS_IN_IMAGE 312U
#define VDI_HEADER_OFFSET_BLOCKS_ALLOCATED 316U
#define VDI_HEADER_OFFSET_UUID_CREATE 320U
#define VDI_HEADER_OFFSET_UUID_MODIFY 336U
#define VDI_HEADER_OFFSET_UUID_LINKAGE 352U
#define VDI_HEADER_OFFSET_UUID_PARENT_MODIFY 368U
#define VDI_HEADER_OFFSET_LCHS_CYLINDERS 384U
#define VDI_HEADER_OFFSET_LCHS_HEADS 388U
#define VDI_HEADER_OFFSET_LCHS_SECTORS 392U
#define VDI_HEADER_OFFSET_LCHS_SECTOR_SIZE 396U

typedef struct vdi_pre_header {
    char text[64];
    uint32_t signature;
    uint32_t version;
} vdi_pre_header;

typedef struct vdi_header {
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
    unsigned char uuid_create[16];
    unsigned char uuid_modify[16];
    unsigned char uuid_linkage[16];
    unsigned char uuid_parent_modify[16];
    uint32_t lchs_cylinders;
    uint32_t lchs_heads;
    uint32_t lchs_sectors;
    uint32_t lchs_sector_size;
} vdi_header;

typedef struct vdi_file_context {
    uint32_t magic;
    vdi_host host;
    vdi_pre_header pre_header;
    vdi_header header;
    uint32_t* block_map;
    unsigned char* allocated_entries;
    uint32_t block_map_bytes;
    uint32_t block_map_padded_bytes;
    uint32_t total_block_span;
    uint32_t next_block_entry;
    int read_only;
    /* Read-only parent image for a DIFF image; NULL for base images. */
    struct vdi_file_context* parent;
    /* Set when a transaction failed after its journal became durable but
     * before it was cleared.  The in-memory view no longer matches the disk
     * image; further I/O must be refused until the image is reopened and the
     * journal is replayed. */
    int recovery_required;
    img_plugin_lock lock;
} vdi_file_context;

/* Ancestor chain used while resolving a DIFF parent chain; a candidate whose
 * uuidCreate matches any ancestor closes a cycle. */
typedef struct vdi_ancestor {
    const unsigned char* uuid_create;
    const struct vdi_ancestor* previous;
} vdi_ancestor;

int vdi_block_is_allocated(uint32_t block_entry);
int vdi_block_is_free(uint32_t block_entry);
int vdi_block_is_zero(uint32_t block_entry);
int vdi_block_entry_is_valid(uint32_t block_entry, uint32_t blocks_in_image);
int vdi_is_supported_image_type(uint32_t image_type);
int vdi_is_power_of_two_u32(uint32_t value);
int vdi_is_valid_block_geometry(uint32_t block_size, uint32_t block_extra);
uint32_t vdi_round_up_u32(uint32_t value, uint32_t alignment);
void vdi_zero_uuid(unsigned char* uuid);
int vdi_uuid_is_zero(const unsigned char* uuid);
void vdi_uuid_generate(unsigned char* uuid);
void vdi_mark_modified(vdi_file_context* context);
int vdi_create_has_parent_path(const vdi_file_options* options);

img_status vdi_load_header(vdi_host* host, vdi_file_context* context);
img_status vdi_read_header_file(const char* path, vdi_header* header);
img_status vdi_load_block_map(vdi_host* host, vdi_file_context* context);
img_status vdi_load_block_map_raw(vdi_host* host, vdi_file_context* context);
img_status vdi_context_check_repair(
    vdi_file_context* context,
    uint32_t repair_flags,
    int apply,
    uint32_t* repair_needed_out,
    vdi_repair_result* result);
img_status vdi_read_block_map_host(
    const vdi_host* host,
    uint32_t offset_bmap,
    uint32_t blocks_in_image,
    uint32_t** block_map_out);
void vdi_encode_block_map(
    unsigned char* raw_map,
    const uint32_t* block_map,
    uint32_t blocks_in_image,
    uint32_t block_map_padded_bytes);
img_status vdi_store_pre_header(vdi_file_context* context);
img_status vdi_store_header(vdi_file_context* context);
img_status vdi_store_block_map(vdi_file_context* context);
img_status vdi_sync(vdi_file_context* context);

img_status vdi_rebuild_allocation_state(vdi_file_context* context);
img_status vdi_block_map_data_end(
    const vdi_file_context* context,
    const uint32_t* block_map,
    unsigned char* allocated_entries,
    uint64_t* data_end);
img_status vdi_compute_block_map_geometry(
    uint64_t disk_size_bytes,
    uint32_t block_size,
    uint32_t* blocks_in_image,
    uint32_t* block_map_bytes,
    uint32_t* block_map_padded_bytes);
img_status vdi_calculate_layout(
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
img_status vdi_write_initial_layout(vdi_file_context* context);
img_status vdi_prepare_layout(
    vdi_file_context* context,
    const vdi_file_options* options);
uint64_t vdi_get_block_host_base(
    const vdi_file_context* context,
    uint32_t block_entry);
img_status vdi_get_block_data_offset(
    const vdi_file_context* context,
    uint32_t block_entry,
    uint64_t* data_offset);
img_status vdi_context_read_block(
    const vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    void* data,
    uint32_t length);
img_status vdi_context_write_block(
    vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    const void* data,
    uint32_t length);
img_status vdi_context_fill_block(
    vdi_file_context* context,
    uint32_t block_index,
    uint32_t offset_in_block,
    uint32_t length,
    uint8_t value);

int vdi_ancestor_contains_uuid(
    const vdi_ancestor* ancestors,
    const unsigned char* uuid_create);
img_status vdi_find_parent_path(
    const char* child_path,
    const vdi_header* child_header,
    char** parent_path_out);
img_status vdi_open_existing_context(
    const char* path,
    int read_only,
    const vdi_ancestor* ancestors,
    vdi_file_context** out_context);
void vdi_context_free(vdi_file_context* context);

img_status vdi_get_context(img_instance* instance, vdi_file_context** context);
byteio_status vdi_context_read_at(vdi_file_context* context, uint64_t offset, void* data, uint64_t length);
byteio_status vdi_context_write_at(vdi_file_context* context, uint64_t offset, const void* data, uint64_t length);
byteio_status vdi_context_fill_range(vdi_file_context* context, uint64_t offset, uint64_t length, uint8_t value);
byteio_status vdi_context_flush(vdi_file_context* context);
img_status vdi_io_resize(img_instance* instance, uint64_t size_bytes);
void vdi_io_close(img_instance* instance);

img_status vdi_resize_dynamic(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes);
img_status vdi_resize_fixed(
    vdi_file_context* context,
    uint64_t target_size_bytes,
    uint32_t new_blocks_in_image,
    uint32_t new_block_map_bytes,
    uint32_t new_block_map_padded_bytes);

img_status vdi_build_reverse_block_map(
    const vdi_file_context* context,
    uint32_t* reverse_block_map);
img_status vdi_copy_host_range(
    vdi_host* host,
    uint64_t dst_offset,
    uint64_t src_offset,
    uint64_t length);
img_status vdi_block_data_is_zero(
    const vdi_file_context* context,
    uint32_t block_entry,
    int* is_zero);

#ifdef __cplusplus
}
#endif

#endif
