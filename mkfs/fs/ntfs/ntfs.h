#ifndef YUMEDISK_MKFS_NTFS_H
#define YUMEDISK_MKFS_NTFS_H

#include "../../backend/file/file.h"
#include "../../common.h"

#include <stddef.h>
#include <stdint.h>

#define NTFS_BOOT_SECTOR_COUNT 16U
#define NTFS_SYSTEM_RECORD_COUNT 20U
/* NTFS volume floor is 64 MiB. GPT/MBR metadata and alignment take up to
 * 1 MiB from the image before the partition view starts, so the check on the
 * partition size uses the floor minus that reserve. */
#define NTFS_MIN_VOLUME_SIZE_BYTES (64ULL * 1024ULL * 1024ULL)
#define NTFS_PARTITION_METADATA_RESERVE_BYTES (1024ULL * 1024ULL)
#define NTFS_LOGFILE_DEFAULT_BYTES (1024ULL * 1024ULL)
#define NTFS_UPCASE_TABLE_BYTES 131072U
#define NTFS_ATTRDEF_ENTRY_BYTES 160U
#define NTFS_ATTRDEF_TABLE_BYTES (16U * NTFS_ATTRDEF_ENTRY_BYTES)

typedef uint32_t ntfs_attr_type;
typedef uint32_t ntfs_collation_rule;
typedef uint32_t ntfs_file_attribute;
typedef uint32_t ntfs_file_name_flag;
typedef uint16_t ntfs_record_flag;

#define NTFS_ATTR_STANDARD_INFORMATION UINT32_C(0x10)
#define NTFS_ATTR_ATTRIBUTE_LIST UINT32_C(0x20)
#define NTFS_ATTR_FILE_NAME UINT32_C(0x30)
#define NTFS_ATTR_OBJECT_ID UINT32_C(0x40)
#define NTFS_ATTR_SECURITY_DESCRIPTOR UINT32_C(0x50)
#define NTFS_ATTR_VOLUME_NAME UINT32_C(0x60)
#define NTFS_ATTR_VOLUME_INFORMATION UINT32_C(0x70)
#define NTFS_ATTR_DATA UINT32_C(0x80)
#define NTFS_ATTR_INDEX_ROOT UINT32_C(0x90)
#define NTFS_ATTR_INDEX_ALLOCATION UINT32_C(0xA0)
#define NTFS_ATTR_BITMAP UINT32_C(0xB0)
#define NTFS_ATTR_REPARSE_POINT UINT32_C(0xC0)
#define NTFS_ATTR_EA_INFORMATION UINT32_C(0xD0)
#define NTFS_ATTR_EA UINT32_C(0xE0)
#define NTFS_ATTR_LOGGED_UTILITY_STREAM UINT32_C(0x100)
#define NTFS_ATTR_END UINT32_MAX

#define NTFS_COLLATION_BINARY UINT32_C(0x00000000)
#define NTFS_COLLATION_FILE_NAME UINT32_C(0x00000001)
#define NTFS_COLLATION_ULONG UINT32_C(0x00000010)
#define NTFS_COLLATION_SID UINT32_C(0x00000011)
#define NTFS_COLLATION_SECURITY_HASH UINT32_C(0x00000012)
#define NTFS_COLLATION_ULONGS UINT32_C(0x00000013)

#define NTFS_FILE_ATTRIBUTE_HIDDEN UINT32_C(0x00000002)
#define NTFS_FILE_ATTRIBUTE_SYSTEM UINT32_C(0x00000004)
#define NTFS_FILE_ATTRIBUTE_DIRECTORY UINT32_C(0x00000010)
#define NTFS_FILE_ATTRIBUTE_ARCHIVE UINT32_C(0x00000020)
#define NTFS_FILE_ATTRIBUTE_VIEW_INDEX UINT32_C(0x20000000)

#define NTFS_FILE_NAME_FLAG_DIRECTORY UINT32_C(0x10000000)

#define NTFS_RECORD_FLAG_IN_USE UINT16_C(0x0001)
#define NTFS_RECORD_FLAG_DIRECTORY UINT16_C(0x0002)
#define NTFS_RECORD_FLAG_EXTENSION UINT16_C(0x0004)
#define NTFS_RECORD_FLAG_INDEX_PRESENT UINT16_C(0x0008)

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

mkfs_status ntfs_build_plan(const mkfs_options* options, const mkfs_volume_info* volume, ntfs_plan* plan);
mkfs_status ntfs_format_volume(img_file* volume_file, const mkfs_options* options, const mkfs_volume_info* volume);

#endif
