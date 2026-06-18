#ifndef IMGFMT_VDI_H
#define IMGFMT_VDI_H

#include <img/img_api.h>
#include <img/img_file.h>
#include <img/img_io.h>

#include <stdint.h>

typedef struct imgfmt_vdi_file_options imgfmt_vdi_file_options;
typedef struct imgfmt_vdi_uuid_set imgfmt_vdi_uuid_set;
typedef struct imgfmt_vdi_file_info imgfmt_vdi_file_info;
typedef struct imgfmt_vdi_repair_result imgfmt_vdi_repair_result;
typedef enum imgfmt_vdi_image_type {
    IMGFMT_VDI_IMAGE_TYPE_DYNAMIC = 1,
    IMGFMT_VDI_IMAGE_TYPE_FIXED = 2
} imgfmt_vdi_image_type;
typedef enum imgfmt_vdi_uuid_regenerate_flags {
    IMGFMT_VDI_UUID_REGENERATE_IMAGE = 1u << 0,
    IMGFMT_VDI_UUID_REGENERATE_MODIFY = 1u << 1,
    IMGFMT_VDI_UUID_REGENERATE_LINK = 1u << 2,
    IMGFMT_VDI_UUID_REGENERATE_PARENT = 1u << 3,
    IMGFMT_VDI_UUID_REGENERATE_ALL =
        IMGFMT_VDI_UUID_REGENERATE_IMAGE |
        IMGFMT_VDI_UUID_REGENERATE_MODIFY |
        IMGFMT_VDI_UUID_REGENERATE_LINK |
        IMGFMT_VDI_UUID_REGENERATE_PARENT
} imgfmt_vdi_uuid_regenerate_flags;
typedef enum imgfmt_vdi_repair_flags {
    IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO = 1u << 0,
    IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO = 1u << 1,
    IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE = 1u << 2,
    IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED = 1u << 3,
    IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP = 1u << 4,
    IMGFMT_VDI_REPAIR_ALL_SAFE =
        IMGFMT_VDI_REPAIR_IMAGE_UUID_IF_ZERO |
        IMGFMT_VDI_REPAIR_MODIFY_UUID_IF_ZERO |
        IMGFMT_VDI_REPAIR_CLEAR_BASE_LINKAGE |
        IMGFMT_VDI_REPAIR_BLOCKS_ALLOCATED |
        IMGFMT_VDI_REPAIR_FIXED_BLOCK_MAP
} imgfmt_vdi_repair_flags;

struct imgfmt_vdi_file_options {
    int has_create_disk_size;
    uint64_t create_disk_size_bytes;
    int has_create_image_type;
    uint32_t create_image_type;
    int has_create_block_size;
    uint32_t create_block_size_bytes;
    int has_create_block_extra;
    uint32_t create_block_extra_bytes;
};

struct imgfmt_vdi_uuid_set {
    uint8_t image_uuid[16];
    uint8_t modify_uuid[16];
    uint8_t link_uuid[16];
    uint8_t parent_uuid[16];
};

struct imgfmt_vdi_file_info {
    uint32_t image_type;
    uint64_t disk_size_bytes;
    uint32_t block_size_bytes;
    uint32_t block_extra_bytes;
    uint32_t blocks_in_image;
    uint32_t blocks_allocated;
    uint64_t host_size_bytes;
};

struct imgfmt_vdi_repair_result {
    uint32_t applied_flags;
    uint32_t blocks_allocated;
    uint64_t host_size_bytes;
};

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status imgfmt_vdi_file_open_with_options(
    img_io* host_io,
    const imgfmt_vdi_file_options* options,
    img_file* vdi_file);

IMG_API img_status imgfmt_vdi_file_open(img_io* host_io, img_file* vdi_file);
IMG_API img_status imgfmt_vdi_file_get_info(img_file* file, imgfmt_vdi_file_info* info);
IMG_API img_status imgfmt_vdi_file_get_uuids(img_file* file, imgfmt_vdi_uuid_set* uuids);
IMG_API img_status imgfmt_vdi_file_set_uuids(img_file* file, const imgfmt_vdi_uuid_set* uuids);
IMG_API img_status imgfmt_vdi_file_regenerate_uuids(img_file* file, uint32_t regenerate_flags);
IMG_API img_status imgfmt_vdi_file_check_and_repair(
    img_file* file,
    uint32_t repair_flags,
    imgfmt_vdi_repair_result* result);
IMG_API img_status imgfmt_vdi_file_discard_range(img_file* file, uint64_t offset, uint64_t length);
IMG_API img_status imgfmt_vdi_file_compact(img_file* file);

#ifdef __cplusplus
}
#endif

#endif
