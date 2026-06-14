#ifndef YUMEDISK_MKFS_PARTITION_H
#define YUMEDISK_MKFS_PARTITION_H

#include "backend.h"

mkfs_status mkfs_write_partition_table(
    mkfs_file* file,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const mkfs_backend* backend);

#endif
