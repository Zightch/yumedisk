#ifndef YUMEDISK_MKFS_FORMATTER_H
#define YUMEDISK_MKFS_FORMATTER_H

#include "media.h"
#include "types.h"

typedef struct mkfs_formatter {
    mkfs_fs_kind fs_kind;
    const char* name;
    uint8_t mbr_partition_type;
    mkfs_status (*format)(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);
} mkfs_formatter;

const mkfs_formatter* mkfs_select_formatter(mkfs_fs_kind fs_kind);

mkfs_status mkfs_format_fat16(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_fat32(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_exfat(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);
mkfs_status mkfs_format_ntfs(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);

#endif
