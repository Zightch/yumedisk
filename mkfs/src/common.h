#ifndef YUMEDISK_MKFS_COMMON_H
#define YUMEDISK_MKFS_COMMON_H

#include <img/img_status.h>

#include <stdint.h>

#define MKFS_FORMAT_NAME_MAX 64

typedef img_status mkfs_status;

typedef enum mkfs_fs_kind {
    MKFS_FS_INVALID = 0,
    MKFS_FS_FAT16 = 1,
    MKFS_FS_FAT32 = 2,
    MKFS_FS_NTFS = 3,
    MKFS_FS_EXFAT = 4
} mkfs_fs_kind;

typedef enum mkfs_partition_kind {
    MKFS_PARTITION_INVALID = 0,
    MKFS_PARTITION_GPT = 1,
    MKFS_PARTITION_MBR = 2
} mkfs_partition_kind;

typedef enum mkfs_format_selection {
    MKFS_FORMAT_SELECTION_AUTO = 0,
    MKFS_FORMAT_SELECTION_EXPLICIT = 1
} mkfs_format_selection;

typedef struct mkfs_options {
    const char* path;
    mkfs_fs_kind fs_kind;
    mkfs_partition_kind partition_kind;
    mkfs_format_selection format_selection;
    char format_name[MKFS_FORMAT_NAME_MAX + 1];
    uint32_t sector_size;
    uint32_t align_sectors;
    int assume_yes;
    int assume_repair;
    int list_plugins;
    int has_new_size;
    uint64_t new_size_mib;
} mkfs_options;

typedef struct mkfs_volume_info {
    uint64_t size_bytes;
    uint64_t total_sectors;
    uint64_t start_lba;
} mkfs_volume_info;

typedef struct mkfs_layout {
    uint64_t total_sectors;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t partition_first_lba;
    uint64_t partition_last_lba;
    uint64_t partition_sector_count;
    uint64_t partition_offset_bytes;
    uint64_t partition_size_bytes;
    uint64_t gpt_primary_header_lba;
    uint64_t gpt_primary_entries_lba;
    uint64_t gpt_backup_entries_lba;
    uint64_t gpt_backup_header_lba;
    uint32_t gpt_entry_count;
    uint32_t gpt_entry_size;
    uint32_t gpt_entry_sectors;
} mkfs_layout;

#endif
