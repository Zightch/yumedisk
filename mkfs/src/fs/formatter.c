#include "formatter.h"

#include "../common/util.h"
#include "ntfs/ntfs.h"

#include <string.h>

static const mkfs_formatter MKFS_FORMATTERS[] = {
    { MKFS_FILESYSTEM_FAT16, "fat16", 0x0EU, mkfs_format_fat16 },
    { MKFS_FILESYSTEM_FAT32, "fat32", 0x0CU, mkfs_format_fat32 },
    { MKFS_FILESYSTEM_NTFS, "ntfs", 0x07U, ntfs_format_volume },
    { MKFS_FILESYSTEM_EXFAT, "exfat", 0x07U, mkfs_format_exfat }
};

const mkfs_formatter* mkfs_select_formatter(mkfs_filesystem_kind kind)
{
    size_t index;

    for (index = 0U; index < MKFS_ARRAY_COUNT(MKFS_FORMATTERS); ++index) {
        if (MKFS_FORMATTERS[index].kind == kind) {
            return &MKFS_FORMATTERS[index];
        }
    }
    return NULL;
}

const char* mkfs_filesystem_name(mkfs_filesystem_kind kind)
{
    const mkfs_formatter* formatter = mkfs_select_formatter(kind);

    return (formatter != NULL) ? formatter->name : "invalid";
}

mkfs_status mkfs_filesystem_validate_image_size(
    mkfs_filesystem_kind kind,
    uint64_t image_size_bytes)
{
    if (mkfs_select_formatter(kind) == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((kind == MKFS_FILESYSTEM_NTFS) &&
        (image_size_bytes < MKFS_NTFS_MIN_IMAGE_SIZE_BYTES)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_filesystem_format(
    byteio* partition_io,
    const mkfs_filesystem_request* request,
    mkfs_filesystem_result* out_result)
{
    const mkfs_formatter* formatter;
    mkfs_volume_geometry volume;
    mkfs_status status;

    if (out_result == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_result, 0, sizeof(*out_result));
    if (!byteio_is_valid(partition_io) || (request == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    formatter = mkfs_select_formatter(request->kind);
    if (formatter == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if (!mkfs_is_valid_sector_size(request->sector_size) ||
        (request->align_sectors == 0U)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((partition_io->size_bytes == 0U) ||
        ((partition_io->size_bytes % (uint64_t)request->sector_size) != 0U)) {
        return MKFS_STATUS_LAYOUT_ERROR;
    }

    memset(&volume, 0, sizeof(volume));
    volume.size_bytes = partition_io->size_bytes;
    volume.total_sectors = partition_io->size_bytes / (uint64_t)request->sector_size;
    volume.start_lba = request->partition_start_lba;
    volume.sector_size = request->sector_size;
    volume.align_sectors = request->align_sectors;

    status = formatter->format(partition_io, &volume);
    if (status == MKFS_STATUS_OK) {
        out_result->mbr_partition_type = formatter->mbr_partition_type;
    }
    return status;
}
