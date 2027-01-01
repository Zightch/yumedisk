#ifndef YUMEDISK_MKFS_PARTITION_INTERNAL_H
#define YUMEDISK_MKFS_PARTITION_INTERNAL_H

#include <mkfs/partition.h>

/* Supply exactly one source. Only a planner-produced layout reaches I/O. */
mkfs_status mkfs_partition_resolve(
    const byteio* disk_io,
    const mkfs_partition_layout* layout,
    const mkfs_partition_plan_handle* plan,
    mkfs_partition_layout* out);

#endif
