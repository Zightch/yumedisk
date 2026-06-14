#ifndef YUMEDISK_MKFS_PARTITION_H
#define YUMEDISK_MKFS_PARTITION_H

#include "formatter.h"

mkfs_status mkfs_write_partition_table(
    mkfs_media* media,
    const mkfs_options* options,
    const mkfs_layout* layout,
    const mkfs_formatter* formatter);

#endif
