#ifndef YUMEDISK_MKFS_FORMATS_VDI_API_H
#define YUMEDISK_MKFS_FORMATS_VDI_API_H

#ifdef __cplusplus
extern "C" {
#endif

#include <img/img_instance.h>
#include <img/img_status.h>

#include <stdint.h>

typedef struct vdi_file_options {
    int has_create_disk_size;
    uint64_t create_disk_size_bytes;
    int has_create_image_type;
    uint32_t create_image_type;
    int has_create_block_size;
    uint32_t create_block_size_bytes;
    int has_create_block_extra;
    uint32_t create_block_extra_bytes;
    /* Diff image creation: a parent path supplies capacity, block size and
     * parent UUIDs; the explicit UUID fields can be used without a path. */
    int has_create_parent_path;
    const char* create_parent_path;
    int has_create_parent_image_uuid;
    uint8_t create_parent_image_uuid[16];
    int has_create_parent_modify_uuid;
    uint8_t create_parent_modify_uuid[16];
} vdi_file_options;

typedef struct vdi_uuid_set {
    uint8_t create_uuid[16];
    uint8_t modify_uuid[16];
    uint8_t linkage_uuid[16];
    uint8_t parent_modify_uuid[16];
} vdi_uuid_set;

typedef struct vdi_file_info {
    uint32_t image_type;
    uint64_t disk_size_bytes;
    uint32_t block_size_bytes;
    uint32_t block_extra_bytes;
    uint32_t blocks_in_image;
    uint32_t blocks_allocated;
    uint64_t host_size_bytes;
} vdi_file_info;

typedef struct vdi_repair_result {
    uint32_t applied_flags;
    uint32_t blocks_allocated;
    uint64_t host_size_bytes;
} vdi_repair_result;

/* VirtualBox VDI image types.  NORMAL is the dynamic base image. */
typedef enum vdi_image_type {
    VDI_IMAGE_TYPE_NORMAL = 1,
    VDI_IMAGE_TYPE_FIXED = 2,
    VDI_IMAGE_TYPE_UNDO = 3,
    VDI_IMAGE_TYPE_DIFF = 4
} vdi_image_type;

typedef enum vdi_uuid_regenerate_flags {
    VDI_UUID_REGENERATE_CREATE = 1u << 0,
    VDI_UUID_REGENERATE_MODIFY = 1u << 1,
    VDI_UUID_REGENERATE_LINKAGE = 1u << 2,
    VDI_UUID_REGENERATE_PARENT_MODIFY = 1u << 3,
    VDI_UUID_REGENERATE_ALL =
        VDI_UUID_REGENERATE_CREATE |
        VDI_UUID_REGENERATE_MODIFY |
        VDI_UUID_REGENERATE_LINKAGE |
        VDI_UUID_REGENERATE_PARENT_MODIFY
} vdi_uuid_regenerate_flags;

typedef enum vdi_repair_flags {
    VDI_REPAIR_IMAGE_UUID_IF_ZERO = 1u << 0,
    VDI_REPAIR_MODIFY_UUID_IF_ZERO = 1u << 1,
    VDI_REPAIR_CLEAR_BASE_LINKAGE = 1u << 2,
    VDI_REPAIR_BLOCKS_ALLOCATED = 1u << 3,
    VDI_REPAIR_FIXED_BLOCK_MAP = 1u << 4,
    VDI_REPAIR_ALL_SAFE =
        VDI_REPAIR_IMAGE_UUID_IF_ZERO |
        VDI_REPAIR_MODIFY_UUID_IF_ZERO |
        VDI_REPAIR_CLEAR_BASE_LINKAGE |
        VDI_REPAIR_BLOCKS_ALLOCATED |
        VDI_REPAIR_FIXED_BLOCK_MAP
} vdi_repair_flags;

img_status vdi_open_with_options(
    const char* path,
    uint32_t open_flags,
    const vdi_file_options* options,
    img_instance* out_io);

img_status vdi_file_get_info(img_instance* io, vdi_file_info* info);
img_status vdi_file_get_uuids(img_instance* io, vdi_uuid_set* uuids);
img_status vdi_file_set_uuids(img_instance* io, const vdi_uuid_set* uuids);
img_status vdi_file_regenerate_uuids(img_instance* io, uint32_t regenerate_flags);
img_status vdi_file_check_and_repair(
    img_instance* io,
    uint32_t repair_flags,
    vdi_repair_result* result);
img_status vdi_file_discard_range(img_instance* io, uint64_t offset, uint64_t length);
img_status vdi_file_compact(img_instance* io);

#ifdef __cplusplus
}
#endif

#endif
