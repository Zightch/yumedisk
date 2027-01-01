#ifndef YUMEDISK_MKFS_FORMATS_VMDK_INTERNAL_H
#define YUMEDISK_MKFS_FORMATS_VMDK_INTERNAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_instance.h>
#include <img/img_status.h>

#include "../common/plugin_sync.h"
#include "host.h"
#include "vmdk_api.h"

#include <stddef.h>
#include <stdint.h>

#define VMDK_SECTOR_SIZE UINT32_C(512)
#define VMDK_HEADER_SIZE UINT32_C(512)

#define VMDK_SPARSE_MAGIC UINT32_C(0x564d444b)

#define VMDK_SPARSE_VERSION_MIN UINT32_C(1)
#define VMDK_SPARSE_VERSION_STREAM UINT32_C(3)

#define VMDK_FLAG_NEWLINE_DETECT UINT32_C(0x00000001)
#define VMDK_FLAG_REDUNDANT_GD UINT32_C(0x00000002)
#define VMDK_FLAG_ZEROED_GRAIN UINT32_C(0x00000004)
#define VMDK_FLAG_SUPPORTED \
    (VMDK_FLAG_NEWLINE_DETECT | VMDK_FLAG_REDUNDANT_GD | VMDK_FLAG_ZEROED_GRAIN)

#define VMDK_DEFAULT_GRAIN_SIZE_SECTORS UINT32_C(128)
#define VMDK_GRAIN_SIZE_MIN_SECTORS UINT32_C(16)
#define VMDK_GRAIN_SIZE_MAX_SECTORS UINT32_C(0x200000)
#define VMDK_DEFAULT_NUM_GTES_PER_GT UINT32_C(512)

#define VMDK_DESCRIPTOR_OFFSET_SECTORS UINT64_C(1)
#define VMDK_DESCRIPTOR_SIZE_SECTORS UINT64_C(20)
#define VMDK_DESCRIPTOR_MAX_BYTES (UINT64_C(1024) * UINT64_C(1024))
#define VMDK_DESCRIPTOR_LINE_MAX 4096U
#define VMDK_MAX_EXTENTS 64U
#define VMDK_EXTENT_FILENAME_MAX 1024U
#define VMDK_CREATE_TYPE_MAX 64U
#define VMDK_ADAPTER_TYPE_MAX 64U
#define VMDK_PATH_MAX 4096U

#define VMDK_DEFAULT_SPLIT_BYTES \
    (UINT64_C(2047) * UINT64_C(1024) * UINT64_C(1024))

#define VMDK_CID_NO_PARENT UINT32_C(0xffffffff)
#define VMDK_CONTEXT_MAGIC UINT32_C(0x564d4456)
#define VMDK_PARENT_MAX_DEPTH 64U

/* VMDK4 sparse header field offsets. */
#define VMDK_HEADER_OFFSET_MAGIC 0U
#define VMDK_HEADER_OFFSET_VERSION 4U
#define VMDK_HEADER_OFFSET_FLAGS 8U
#define VMDK_HEADER_OFFSET_CAPACITY 12U
#define VMDK_HEADER_OFFSET_GRAIN_SIZE 20U
#define VMDK_HEADER_OFFSET_DESCRIPTOR_OFFSET 28U
#define VMDK_HEADER_OFFSET_DESCRIPTOR_SIZE 36U
#define VMDK_HEADER_OFFSET_NUM_GTES_PER_GT 44U
#define VMDK_HEADER_OFFSET_RGD_OFFSET 48U
#define VMDK_HEADER_OFFSET_GD_OFFSET 56U
#define VMDK_HEADER_OFFSET_OVERHEAD 64U
#define VMDK_HEADER_OFFSET_UNCLEAN 72U
#define VMDK_HEADER_OFFSET_NEWLINE 73U
#define VMDK_HEADER_OFFSET_COMPRESS_ALGORITHM 77U

uint32_t vmdk_read_le32(const unsigned char* data);
uint64_t vmdk_read_le64(const unsigned char* data);
void vmdk_write_le32(unsigned char* data, uint32_t value);
void vmdk_write_le64(unsigned char* data, uint64_t value);
char vmdk_ascii_lower(char value);
int vmdk_sectors_to_bytes(uint64_t sectors, uint64_t* bytes_out);

typedef enum vmdk_extent_access {
    VMDK_ACCESS_RW = 0,
    VMDK_ACCESS_RDONLY = 1,
    VMDK_ACCESS_NOACCESS = 2
} vmdk_extent_access;

typedef struct vmdk_ddb {
    char adapter_type[VMDK_ADAPTER_TYPE_MAX];
    int has_adapter_type;
    int has_cylinders;
    int has_heads;
    int has_sectors;
    uint64_t cylinders;
    uint64_t heads;
    uint64_t sectors;
    int has_virtual_hw_version;
    uint32_t virtual_hw_version;
    int has_tools_version;
    uint64_t tools_version;
    int has_uuid_image;
    int has_uuid_parent;
    int has_uuid_modification;
    int has_uuid_parentmodification;
    unsigned char uuid_image[16];
    unsigned char uuid_parent[16];
    unsigned char uuid_modification[16];
    unsigned char uuid_parentmodification[16];
} vmdk_ddb;

typedef struct vmdk_extent_desc {
    vmdk_extent_access access;
    uint64_t size_sectors;
    char type[32];
    char filename[VMDK_EXTENT_FILENAME_MAX];
    int has_offset;
    uint64_t offset_sectors;
} vmdk_extent_desc;

typedef struct vmdk_descriptor {
    uint32_t version;
    uint32_t cid;
    uint32_t parent_cid;
    char create_type[VMDK_CREATE_TYPE_MAX];
    int has_parent_file_hint;
    char parent_file_name_hint[VMDK_EXTENT_FILENAME_MAX];
    int has_change_track_path;
    uint32_t extent_count;
    vmdk_extent_desc extents[VMDK_MAX_EXTENTS];
    vmdk_ddb ddb;
} vmdk_descriptor;

typedef struct vmdk_sparse_header {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint64_t capacity_sectors;
    uint64_t grain_size_sectors;
    uint64_t descriptor_offset_sectors;
    uint64_t descriptor_size_sectors;
    uint32_t num_gtes_per_gt;
    uint64_t rgd_offset_sectors;
    uint64_t gd_offset_sectors;
    uint64_t grain_offset_sectors;
    uint8_t unclean_shutdown;
    uint8_t newline[4];
    uint16_t compress_algorithm;
} vmdk_sparse_header;

typedef struct vmdk_sparse_layout {
    uint64_t grain_count;
    uint64_t gt_count;
    uint64_t gd_sectors;
    uint64_t gt_sectors;
} vmdk_sparse_layout;

/* Sector ranges of the sparse metadata regions resolved from the header and
 * validated against the host extent size. */
typedef struct vmdk_sparse_geometry {
    uint64_t descriptor_start;
    uint64_t descriptor_end;
    uint64_t gd_offset;
    uint64_t gd_end;
    uint64_t rgd_offset;
    uint64_t rgd_end;
    int has_redundant;
} vmdk_sparse_geometry;

/* Metadata scan mode used while opening or checking a sparse extent. */
typedef enum vmdk_metadata_mode {
    VMDK_METADATA_MODE_NONE = 0U,
    VMDK_METADATA_MODE_CHECK = 1U,
    VMDK_METADATA_MODE_SAFE_REPAIR = 2U
} vmdk_metadata_mode;

typedef struct vmdk_sparse_extent {
    vmdk_sparse_header header;
    vmdk_sparse_layout layout;
    /* GT sector offsets in the host file indexed by GT number. */
    uint32_t* gd_entries;
    uint32_t* rgd_entries;
    uint64_t allocated_grains;
    uint64_t next_grain_sector;
} vmdk_sparse_extent;

typedef struct vmdk_extent {
    int is_sparse;
    uint64_t start_sector;
    uint64_t size_sectors;
    uint64_t flat_offset_bytes;
    char path[VMDK_PATH_MAX];
    vmdk_host host;
    vmdk_sparse_extent sparse;
} vmdk_extent;

struct vmdk_disk;

typedef struct vmdk_disk {
    uint32_t magic;
    char path[VMDK_PATH_MAX];
    vmdk_descriptor descriptor;
    vmdk_extent* extents;
    uint32_t extent_count;
    uint64_t capacity_sectors;
    uint64_t size_bytes;
    int read_only;
    /* Read-only parent link chain.  chain_depth is 0 for the top-level
     * disk and increments towards the base image. */
    struct vmdk_disk* parent;
    uint32_t chain_depth;
    /* Descriptor persistence location used for CID updates. */
    int descriptor_embedded;
    uint64_t descriptor_offset_bytes;
    uint64_t descriptor_size_bytes;
    int cid_updated;
    int write_broken;
    img_plugin_lock lock;
} vmdk_disk;

typedef struct vmdk_extent_cursor {
    const vmdk_disk* disk;
    uint64_t offset;
    uint64_t remaining;
    uint32_t index;
} vmdk_extent_cursor;

typedef struct vmdk_ancestor {
    const char* path;
    const struct vmdk_ancestor* previous;
} vmdk_ancestor;

typedef struct vmdk_create_extent {
    char path[VMDK_PATH_MAX];
    int is_sparse;
    uint64_t size_sectors;
    vmdk_sparse_header sparse_header;
    vmdk_sparse_layout sparse_layout;
    uint32_t* gd_entries;
    uint32_t* rgd_entries;
} vmdk_create_extent;

typedef struct vmdk_create_plan {
    char main_path[VMDK_PATH_MAX];
    int standalone_descriptor;
    vmdk_descriptor descriptor;
    uint64_t capacity_sectors;
    uint64_t size_bytes;
    uint32_t extent_count;
    vmdk_create_extent extents[VMDK_MAX_EXTENTS];
    char* descriptor_text;
    size_t descriptor_text_length;
} vmdk_create_plan;

/* descriptor.c */
void vmdk_descriptor_init(vmdk_descriptor* descriptor);
img_status vmdk_descriptor_parse(
    const char* text,
    size_t length,
    vmdk_descriptor* out_descriptor);
img_status vmdk_descriptor_read_text(
    const vmdk_host* host,
    uint64_t size_bytes,
    unsigned char** out_text,
    size_t* out_length);
img_status vmdk_descriptor_generate(
    const vmdk_descriptor* descriptor,
    char* buffer,
    size_t capacity,
    size_t* out_length);
uint32_t vmdk_generate_cid(void);
void vmdk_generate_uuid(unsigned char uuid[16]);
void vmdk_format_uuid(const unsigned char uuid[16], char out[37]);
int vmdk_uuid_is_zero(const unsigned char uuid[16]);
img_status vmdk_path_extract_basename(
    const char* path,
    char* out,
    size_t out_capacity);
img_status vmdk_path_join_directory(
    const char* main_path,
    const char* relative_path,
    char* out,
    size_t out_capacity);
img_status vmdk_path_resolve_relative(
    const char* descriptor_path,
    const char* filename,
    char* out,
    size_t out_capacity);
img_status vmdk_path_normalize_identity(
    const char* path,
    char* out,
    size_t out_capacity);
img_status vmdk_path_relative_from_directory(
    const char* child_path,
    const char* parent_path,
    char* out,
    size_t out_capacity);
int vmdk_path_names_equal(const char* left, const char* right);
int vmdk_text_equals_ascii_ci(const char* left, const char* right);
img_status vmdk_path_same_identity(
    const char* left,
    const char* right,
    int* equal_out);
img_status vmdk_descriptor_patch_cid(
    unsigned char* text,
    size_t length,
    uint32_t cid,
    size_t* out_offset);
img_status vmdk_descriptor_patch_extent_size(
    const unsigned char* text,
    size_t length,
    uint64_t new_size_sectors,
    unsigned char* out,
    size_t out_capacity,
    size_t* out_length);

/* sparse.c */
void vmdk_sparse_encode_header(
    const vmdk_sparse_header* header,
    unsigned char raw[VMDK_HEADER_SIZE]);
void vmdk_sparse_decode_header(
    const unsigned char raw[VMDK_HEADER_SIZE],
    vmdk_sparse_header* header);
img_status vmdk_sparse_validate_header_features(const vmdk_sparse_header* header);
int vmdk_sparse_zeroed_grain_enabled(const vmdk_sparse_header* header);
img_status vmdk_sparse_descriptor_range(
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    uint64_t* offset_sectors_out,
    uint64_t* size_sectors_out);
img_status vmdk_sparse_read_embedded_descriptor(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    int require_zero_padding,
    vmdk_descriptor* out_descriptor);
img_status vmdk_sparse_resolve_geometry(
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    uint64_t host_sectors,
    int has_embedded_descriptor,
    vmdk_sparse_geometry* geometry);
img_status vmdk_sparse_gte_resolve(
    const vmdk_sparse_header* header,
    uint64_t host_sectors,
    uint32_t gte,
    uint64_t* grain_sector_out);
int vmdk_sparse_gt_entry_valid(
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const vmdk_sparse_geometry* geometry,
    uint64_t host_sectors,
    uint64_t entry);
int vmdk_bytes_are_zero(const void* data, uint64_t length);
img_status vmdk_sparse_validate_gt_set(
    const vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    const uint32_t* entries,
    uint64_t host_sectors,
    int* valid_out,
    uint64_t* allocated_out);
img_status vmdk_sparse_calculate_layout(
    uint64_t capacity_sectors,
    uint32_t grain_size_sectors,
    uint32_t num_gtes_per_gt,
    vmdk_sparse_layout* layout);
img_status vmdk_sparse_load_metadata(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t host_sectors,
    int has_embedded_descriptor);
void vmdk_sparse_extent_release(vmdk_sparse_extent* extent);
typedef img_status (*vmdk_grain_read_fn)(
    void* user,
    uint64_t offset,
    void* data,
    size_t length);
img_status vmdk_sparse_read_with_parent(
    const vmdk_host* host,
    const vmdk_sparse_extent* extent,
    uint64_t offset,
    void* data,
    size_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user);
img_status vmdk_sparse_write_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    const void* data,
    size_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user);
img_status vmdk_sparse_fill_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint8_t value,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user);
img_status vmdk_sparse_discard_with_parent(
    vmdk_host* host,
    vmdk_sparse_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint64_t extent_start_bytes,
    vmdk_grain_read_fn parent_read,
    void* parent_user);

/* extent.c */
img_status vmdk_extent_open_flat(
    vmdk_extent* extent,
    const char* path,
    uint64_t size_sectors,
    uint64_t offset_sectors,
    int read_only);
img_status vmdk_extent_open_sparse(
    vmdk_extent* extent,
    const char* path,
    uint64_t size_sectors,
    int read_only,
    uint32_t metadata_mode,
    int* repair_needed_out);
img_status vmdk_extent_read(
    const vmdk_extent* extent,
    uint64_t offset,
    void* data,
    size_t length);
img_status vmdk_extent_write(
    vmdk_extent* extent,
    uint64_t offset,
    const void* data,
    size_t length);
img_status vmdk_extent_fill(
    vmdk_extent* extent,
    uint64_t offset,
    uint64_t length,
    uint8_t value);
img_status vmdk_extent_flush(const vmdk_extent* extent);
void vmdk_extent_release(vmdk_extent* extent);

/* create.c */
img_status vmdk_create_plan_init(
    vmdk_create_plan* plan,
    const char* path,
    uint64_t create_size_bytes,
    uint32_t subformat,
    uint32_t zeroed_grain,
    uint64_t split_size_bytes);
img_status vmdk_create_plan_set_parent(
    vmdk_create_plan* plan,
    const vmdk_descriptor* parent_descriptor,
    uint32_t link_type,
    const char* parent_hint);
void vmdk_create_plan_free(vmdk_create_plan* plan);
img_status vmdk_create_write_sparse_initial(
    vmdk_host* host,
    const vmdk_sparse_extent* extent,
    const char* descriptor_text,
    size_t descriptor_length,
    int embed_descriptor);
img_status vmdk_create_write_flat_initial(
    vmdk_host* host,
    uint64_t size_bytes);

/* parent.c */
img_status vmdk_disk_resolve_parent(
    vmdk_disk* disk,
    const vmdk_ancestor* ancestors);

/* repair.c */
img_status vmdk_sparse_check_repair_metadata(
    vmdk_host* host,
    const vmdk_sparse_header* header,
    const vmdk_sparse_layout* layout,
    int has_embedded_descriptor,
    uint32_t metadata_mode,
    vmdk_repair_result* result,
    int* repair_needed_out);

/* disk.c */
img_status vmdk_disk_open_stream(
    const char* path,
    FILE* stream,
    uint64_t size_bytes,
    int read_only,
    uint32_t metadata_mode,
    uint32_t depth,
    const vmdk_ancestor* ancestors,
    vmdk_disk** out_disk,
    int* repair_needed_out);
img_status vmdk_disk_open_existing(
    const char* path,
    int read_only,
    uint32_t metadata_mode,
    uint32_t depth,
    const vmdk_ancestor* ancestors,
    vmdk_disk** out_disk,
    int* repair_needed_out);
img_status vmdk_disk_read_internal(
    const vmdk_disk* disk,
    uint64_t offset,
    void* data,
    size_t length);
img_status vmdk_disk_note_write(vmdk_disk* disk);
void vmdk_disk_free(vmdk_disk* disk);
img_status vmdk_disk_parent_read(
    void* user,
    uint64_t offset,
    void* data,
    size_t length);
img_status vmdk_disk_extent_next(
    vmdk_extent_cursor* cursor,
    vmdk_extent** extent_out,
    uint64_t* local_offset_out,
    uint64_t* chunk_out,
    uint64_t* extent_start_out);
int vmdk_disk_is_monolithic_sparse(const vmdk_disk* disk);
img_status vmdk_get_disk(img_instance* instance, vmdk_disk** out_disk);
byteio_status vmdk_context_read_at(vmdk_disk* disk, uint64_t offset, void* data, uint64_t length);
byteio_status vmdk_context_write_at(vmdk_disk* disk, uint64_t offset, const void* data, uint64_t length);
byteio_status vmdk_context_fill_range(vmdk_disk* disk, uint64_t offset, uint64_t length, uint8_t value);
byteio_status vmdk_context_flush(vmdk_disk* disk);
img_status vmdk_io_resize(img_instance* instance, uint64_t size_bytes);
void vmdk_io_close(img_instance* instance);

/* compact.c (shared monolithicSparse rebuild used by compact and resize) */
img_status vmdk_temp_file_create(
    const char* target_path,
    const char* tag,
    char* out_path,
    size_t out_path_capacity,
    FILE** out_stream);
img_status vmdk_monolithic_rebuild(
    vmdk_disk* disk,
    uint64_t new_capacity_sectors,
    int patch_descriptor_size,
    vmdk_compact_result* result);

/* resize.c */
img_status vmdk_disk_resize(vmdk_disk* disk, uint64_t size_bytes);

#ifdef __cplusplus
}
#endif

#endif
