#ifndef YUMEDISK_MKFS_FORMATTER_H
#define YUMEDISK_MKFS_FORMATTER_H

#include <mkfs/filesystem.h>

#include <byteio.h>
#include <stdint.h>

typedef struct mkfs_volume_geometry {
    uint64_t size_bytes;
    uint64_t total_sectors;
    uint64_t start_lba;
    uint32_t sector_size;
    uint32_t align_sectors;
} mkfs_volume_geometry;

typedef struct mkfs_formatter {
    mkfs_filesystem_kind kind;
    const char* name;
    uint8_t mbr_partition_type;
    mkfs_status (*format)(byteio* volume_file, const mkfs_volume_geometry* volume);
} mkfs_formatter;

const mkfs_formatter* mkfs_select_formatter(mkfs_filesystem_kind kind);

mkfs_status mkfs_format_fat16(byteio* volume_file, const mkfs_volume_geometry* volume);
mkfs_status mkfs_format_fat32(byteio* volume_file, const mkfs_volume_geometry* volume);
mkfs_status mkfs_format_exfat(byteio* volume_file, const mkfs_volume_geometry* volume);

#endif
