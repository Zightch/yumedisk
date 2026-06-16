#ifndef YUMEDISK_MKFS_PARTITION_H
#define YUMEDISK_MKFS_PARTITION_H

#include "../backend/file/file.h"
#include "../common.h"

#include <stdint.h>

typedef struct mkfs_partition_type {
    uint8_t mbr_partition_type;
} mkfs_partition_type;

mkfs_status mkfs_partition_build_layout(const mkfs_options* options, uint64_t file_size_bytes, mkfs_layout* layout);
mkfs_status mkfs_partition_open_volume(img_file* backend_file, const mkfs_layout* layout, img_file* volume_file);
mkfs_status mkfs_partition_write_table(
    img_file* backend_file,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const mkfs_partition_type* partition_type);

#endif
