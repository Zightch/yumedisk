#ifndef YUMEDISK_MKFS_BACKEND_H
#define YUMEDISK_MKFS_BACKEND_H

#include "mkfs.h"

typedef struct mkfs_backend {
    mkfs_fs_kind fs_kind;
    const char* name;
    uint8_t mbr_partition_type;
    mkfs_status (*format)(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout);
} mkfs_backend;

const mkfs_backend* mkfs_select_backend(mkfs_fs_kind fs_kind);

mkfs_status mkfs_format_fat16(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_fat32(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_exfat(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_ntfs(mkfs_file* file, const mkfs_options* options, const mkfs_layout* layout);

#endif
