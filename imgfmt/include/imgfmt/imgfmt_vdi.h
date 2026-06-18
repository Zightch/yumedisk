#ifndef IMGFMT_VDI_H
#define IMGFMT_VDI_H

#include "img_api.h"
#include "img_file.h"
#include "img_io.h"

#include <stdint.h>

typedef struct imgfmt_vdi_file_options imgfmt_vdi_file_options;
typedef enum imgfmt_vdi_image_type {
    IMGFMT_VDI_IMAGE_TYPE_DYNAMIC = 1,
    IMGFMT_VDI_IMAGE_TYPE_FIXED = 2
} imgfmt_vdi_image_type;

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

#ifdef __cplusplus
extern "C" {
#endif

IMG_API img_status imgfmt_vdi_file_open_with_options(
    img_io* host_io,
    const imgfmt_vdi_file_options* options,
    img_file* vdi_file);

IMG_API img_status imgfmt_vdi_file_open(img_io* host_io, img_file* vdi_file);

#ifdef __cplusplus
}
#endif

#endif
