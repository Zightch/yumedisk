#ifndef YUMEDISK_MKFS_COMMON_H
#define YUMEDISK_MKFS_COMMON_H

#include <img/img_format.h>
#include <img/img_status.h>

#include <stdint.h>

typedef img_status mkfs_status;

#define MKFS_STATUS_OK IMG_STATUS_OK
#define MKFS_STATUS_USAGE IMG_STATUS_USAGE
#define MKFS_STATUS_INVALID_ARGUMENT IMG_STATUS_INVALID_ARGUMENT
#define MKFS_STATUS_NOT_FOUND IMG_STATUS_NOT_FOUND
#define MKFS_STATUS_ALREADY_EXISTS IMG_STATUS_ALREADY_EXISTS
#define MKFS_STATUS_IO_ERROR IMG_STATUS_IO_ERROR
#define MKFS_STATUS_UNSUPPORTED IMG_STATUS_UNSUPPORTED
#define MKFS_STATUS_LAYOUT_ERROR IMG_STATUS_LAYOUT_ERROR
#define MKFS_STATUS_NO_MEMORY IMG_STATUS_NO_MEMORY
#define MKFS_STATUS_NOT_IMPLEMENTED IMG_STATUS_NOT_IMPLEMENTED
#define MKFS_STATUS_ABORTED IMG_STATUS_ABORTED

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
    img_format_kind image_format;
    uint32_t sector_size;
    uint32_t align_sectors;
    int assume_yes;
    int has_new_size;
    uint64_t new_size_mib;
} mkfs_options;

typedef struct mkfs_volume_info {
    uint64_t size_bytes;
    uint64_t total_sectors;
    uint64_t start_lba;
} mkfs_volume_info;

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
