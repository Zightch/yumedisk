#ifndef YUMEDISK_MKFS_FORMATTER_H
#define YUMEDISK_MKFS_FORMATTER_H

#include "../backend/file/file.h"
#include "../common.h"

typedef struct mkfs_formatter {
    mkfs_fs_kind fs_kind;
    const char* name;
    uint8_t mbr_partition_type;
    mkfs_status (*format)(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);
} mkfs_formatter;

const mkfs_formatter* mkfs_select_formatter(mkfs_fs_kind fs_kind);

mkfs_status mkfs_format_fat16(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);
mkfs_status mkfs_format_fat32(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);
mkfs_status mkfs_format_exfat(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);
mkfs_status mkfs_format_ntfs(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);

#endif
