#ifndef YUMEDISK_MKFS_FILESYSTEM_H
#define YUMEDISK_MKFS_FILESYSTEM_H

#include "status.h"

#include <byteio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mkfs_filesystem_kind {
    MKFS_FILESYSTEM_INVALID = 0,
    MKFS_FILESYSTEM_FAT16 = 1,
    MKFS_FILESYSTEM_FAT32 = 2,
    MKFS_FILESYSTEM_NTFS = 3,
    MKFS_FILESYSTEM_EXFAT = 4
} mkfs_filesystem_kind;

#define MKFS_NTFS_MIN_IMAGE_SIZE_BYTES (64ULL * 1024ULL * 1024ULL)

typedef struct mkfs_filesystem_request {
    mkfs_filesystem_kind kind;
    uint32_t sector_size;
    uint32_t align_sectors;
    uint64_t partition_start_lba;
} mkfs_filesystem_request;

typedef struct mkfs_filesystem_result {
    uint8_t mbr_partition_type;
} mkfs_filesystem_result;

const char* mkfs_filesystem_name(mkfs_filesystem_kind kind);
mkfs_status mkfs_filesystem_validate_image_size(
    mkfs_filesystem_kind kind,
    uint64_t image_size_bytes);

/*
 * Format one filesystem into partition_io. Geometry uses the partition
 * ByteIO's size_bytes as the volume length and partition_start_lba for
 * boot-sector placement fields. The formatter never flushes, closes or
 * resizes the borrowed partition ByteIO.
 */
mkfs_status mkfs_filesystem_format(
    byteio* partition_io,
    const mkfs_filesystem_request* request,
    mkfs_filesystem_result* out_result);

#ifdef __cplusplus
}
#endif

#endif
