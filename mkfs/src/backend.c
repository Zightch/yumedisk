#include "backend.h"

static const mkfs_backend MKFS_BACKENDS[] = {
    { MKFS_FS_FAT16, "fat16", 0x0EU, mkfs_format_fat16 },
    { MKFS_FS_FAT32, "fat32", 0x0CU, mkfs_format_fat32 },
    { MKFS_FS_NTFS, "ntfs", 0x07U, mkfs_format_ntfs },
    { MKFS_FS_EXFAT, "exfat", 0x07U, mkfs_format_exfat }
};

const mkfs_backend* mkfs_select_backend(mkfs_fs_kind fs_kind) {
    size_t index;
    for (index = 0U; index < (sizeof(MKFS_BACKENDS) / sizeof(MKFS_BACKENDS[0])); ++index) {
        if (MKFS_BACKENDS[index].fs_kind == fs_kind) {
            return &MKFS_BACKENDS[index];
        }
    }
    return NULL;
}
