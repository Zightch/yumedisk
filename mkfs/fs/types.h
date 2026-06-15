#ifndef YUMEDISK_MKFS_TYPES_H
#define YUMEDISK_MKFS_TYPES_H

#include <stdint.h>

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

typedef struct mkfs_options {
    const char* path;
    mkfs_fs_kind fs_kind;
    mkfs_partition_kind partition_kind;
    uint32_t sector_size;
    uint32_t align_sectors;
    int assume_yes;
    int has_new_size;
    uint64_t new_size_mib;
} mkfs_options;

typedef struct mkfs_layout {
    uint64_t total_bytes;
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
