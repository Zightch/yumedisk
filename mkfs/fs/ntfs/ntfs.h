#ifndef YUMEDISK_MKFS_NTFS_H
#define YUMEDISK_MKFS_NTFS_H

#include "layout.h"
#include "media.h"
#include "types.h"

#include <stddef.h>
#include <stdint.h>

#define NTFS_BOOT_SECTOR_COUNT 16U
#define NTFS_SYSTEM_RECORD_COUNT 20U
#define NTFS_MIN_VOLUME_SIZE_BYTES (64ULL * 1024ULL * 1024ULL)
#define NTFS_LOGFILE_DEFAULT_BYTES (1024ULL * 1024ULL)
#define NTFS_UPCASE_TABLE_BYTES 131072U
#define NTFS_ATTRDEF_ENTRY_BYTES 160U
#define NTFS_ATTRDEF_TABLE_BYTES (16U * NTFS_ATTRDEF_ENTRY_BYTES)

typedef enum ntfs_attr_type {
    NTFS_ATTR_STANDARD_INFORMATION = 0x10U,
    NTFS_ATTR_ATTRIBUTE_LIST = 0x20U,
    NTFS_ATTR_FILE_NAME = 0x30U,
    NTFS_ATTR_OBJECT_ID = 0x40U,
    NTFS_ATTR_SECURITY_DESCRIPTOR = 0x50U,
    NTFS_ATTR_VOLUME_NAME = 0x60U,
    NTFS_ATTR_VOLUME_INFORMATION = 0x70U,
    NTFS_ATTR_DATA = 0x80U,
    NTFS_ATTR_INDEX_ROOT = 0x90U,
    NTFS_ATTR_INDEX_ALLOCATION = 0xA0U,
    NTFS_ATTR_BITMAP = 0xB0U,
    NTFS_ATTR_REPARSE_POINT = 0xC0U,
    NTFS_ATTR_EA_INFORMATION = 0xD0U,
    NTFS_ATTR_EA = 0xE0U,
    NTFS_ATTR_LOGGED_UTILITY_STREAM = 0x100U,
    NTFS_ATTR_END = 0xFFFFFFFFUL
} ntfs_attr_type;

typedef enum ntfs_collation_rule {
    NTFS_COLLATION_BINARY = 0x00000000UL,
    NTFS_COLLATION_FILE_NAME = 0x00000001UL,
    NTFS_COLLATION_ULONG = 0x00000010UL,
    NTFS_COLLATION_SID = 0x00000011UL,
    NTFS_COLLATION_SECURITY_HASH = 0x00000012UL,
    NTFS_COLLATION_ULONGS = 0x00000013UL
} ntfs_collation_rule;

typedef enum ntfs_file_attribute {
    NTFS_FILE_ATTRIBUTE_HIDDEN = 0x00000002UL,
    NTFS_FILE_ATTRIBUTE_SYSTEM = 0x00000004UL,
    NTFS_FILE_ATTRIBUTE_DIRECTORY = 0x00000010UL,
    NTFS_FILE_ATTRIBUTE_ARCHIVE = 0x00000020UL,
    NTFS_FILE_ATTRIBUTE_VIEW_INDEX = 0x20000000UL
} ntfs_file_attribute;

typedef enum ntfs_file_name_flag {
    NTFS_FILE_NAME_FLAG_DIRECTORY = 0x10000000UL
} ntfs_file_name_flag;

typedef enum ntfs_record_flag {
    NTFS_RECORD_FLAG_IN_USE = 0x0001U,
    NTFS_RECORD_FLAG_DIRECTORY = 0x0002U,
    NTFS_RECORD_FLAG_EXTENSION = 0x0004U,
    NTFS_RECORD_FLAG_INDEX_PRESENT = 0x0008U
} ntfs_record_flag;

typedef struct ntfs_extent {
    uint64_t lcn;
    uint32_t cluster_count;
    uint64_t data_size;
} ntfs_extent;

typedef struct ntfs_plan {
    uint32_t sector_size;
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;
    uint32_t record_size;
    uint32_t index_size;
    int8_t record_size_code;
    int8_t index_size_code;
    uint32_t mft_record_count;
    uint32_t used_mft_records;
    uint64_t total_sectors;
    uint64_t total_clusters;
    uint64_t volume_serial;
    uint64_t timestamp_filetime;
    uint64_t backup_boot_lcn;
    uint64_t volume_bitmap_size;
    uint64_t mft_bitmap_size;
    ntfs_extent boot_extent;
    ntfs_extent mft_bitmap_extent;
    ntfs_extent mft_extent;
    ntfs_extent mftmirr_extent;
    ntfs_extent logfile_extent;
    ntfs_extent attrdef_extent;
    ntfs_extent volume_bitmap_extent;
    ntfs_extent upcase_extent;
    ntfs_extent root_index_extent;
} ntfs_plan;

uint64_t ntfs_make_file_reference(uint32_t record_number, uint16_t sequence_number);

mkfs_status ntfs_build_plan(const mkfs_options* options, const mkfs_layout* layout, ntfs_plan* plan);
mkfs_status ntfs_format_volume(mkfs_media* media, const mkfs_options* options, const mkfs_layout* layout);

#endif
