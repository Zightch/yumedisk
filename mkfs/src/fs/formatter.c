#include "formatter.h"

#include "../util.h"

static const mkfs_formatter MKFS_FORMATTERS[] = {
    { MKFS_FS_FAT16, "fat16", 0x0EU, mkfs_format_fat16 },
    { MKFS_FS_FAT32, "fat32", 0x0CU, mkfs_format_fat32 },
    { MKFS_FS_NTFS, "ntfs", 0x07U, mkfs_format_ntfs },
    { MKFS_FS_EXFAT, "exfat", 0x07U, mkfs_format_exfat }
};

const mkfs_formatter* mkfs_select_formatter(mkfs_fs_kind fs_kind) {
    size_t index;

    for (index = 0U; index < MKFS_ARRAY_COUNT(MKFS_FORMATTERS); ++index) {
        if (MKFS_FORMATTERS[index].fs_kind == fs_kind) {
            return &MKFS_FORMATTERS[index];
        }
    }
    return NULL;
}
