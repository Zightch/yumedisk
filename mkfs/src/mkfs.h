#ifndef YUMEDISK_MKFS_H
#define YUMEDISK_MKFS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MKFS_MAX_PATH_BYTES 4096U

typedef enum mkfs_status {
    MKFS_STATUS_OK = 0,
    MKFS_STATUS_USAGE = 1,
    MKFS_STATUS_INVALID_ARGUMENT = 2,
    MKFS_STATUS_NOT_FOUND = 3,
    MKFS_STATUS_ALREADY_EXISTS = 4,
    MKFS_STATUS_IO_ERROR = 5,
    MKFS_STATUS_UNSUPPORTED = 6,
    MKFS_STATUS_LAYOUT_ERROR = 7,
    MKFS_STATUS_NO_MEMORY = 8,
    MKFS_STATUS_NOT_IMPLEMENTED = 9
} mkfs_status;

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
    int has_new_size;
    uint64_t new_size_mib;
} mkfs_options;

typedef struct mkfs_file {
    FILE* stream;
    uint64_t size_bytes;
    int created;
} mkfs_file;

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

const char* mkfs_status_string(mkfs_status status);
const char* mkfs_fs_name(mkfs_fs_kind fs_kind);
const char* mkfs_partition_name(mkfs_partition_kind partition_kind);

#endif
