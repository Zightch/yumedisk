#ifndef YUMEDISK_MKFS_FS_H
#define YUMEDISK_MKFS_FS_H

#include "media.h"
#include "types.h"

mkfs_status mkfs_probe(const mkfs_options* options, mkfs_layout* layout);
mkfs_status mkfs_run(const mkfs_options* options, mkfs_layout* layout);

const char* mkfs_fs_name(mkfs_fs_kind fs_kind);
const char* mkfs_partition_name(mkfs_partition_kind partition_kind);

#endif
