#ifndef YUMEDISK_MKFS_FORMAT_H
#define YUMEDISK_MKFS_FORMAT_H

#include "filesystem.h"
#include "partition.h"
#include "status.h"

#include <byteio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mkfs_format_step {
    MKFS_FORMAT_STEP_NONE = 0,
    MKFS_FORMAT_STEP_PLAN = 1,
    MKFS_FORMAT_STEP_VALIDATE = 2,
    MKFS_FORMAT_STEP_OPEN_PARTITION = 3,
    MKFS_FORMAT_STEP_FORMAT_PARTITION = 4,
    MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE = 5,
    MKFS_FORMAT_STEP_FLUSH_DISK = 6
} mkfs_format_step;

typedef struct mkfs_format_request {
    mkfs_filesystem_kind filesystem;
    mkfs_partition_kind partition_kind;
    uint32_t sector_size;
    uint32_t align_sectors;
} mkfs_format_request;

typedef struct mkfs_format_outcome {
    mkfs_format_step failed_step;
    mkfs_partition_layout layout;
    mkfs_filesystem_result filesystem;
} mkfs_format_outcome;

/*
 * Format one partition on a caller-owned writable whole-disk ByteIO.
 * Order: plan -> validate -> open partition -> format filesystem -> write
 * partition table -> flush whole disk. The partition view is released before
 * the table write. The caller keeps ownership of disk_io; this entry never
 * closes, resizes or releases it. No confirmation or terminal interaction is
 * performed here.
 */
mkfs_status mkfs_format_disk(
    byteio* disk_io,
    const mkfs_format_request* request,
    mkfs_format_outcome* out_outcome);

/*
 * Same formatting path using one immutable plan built by the caller (for
 * example before creating a new image). The plan must match request geometry
 * and the actual disk capacity; mismatches are rejected before any write.
 * The caller keeps ownership of the plan and releases it with
 * mkfs_partition_plan_destroy.
 */
mkfs_status mkfs_format_disk_with_plan(
    byteio* disk_io,
    const mkfs_format_request* request,
    const mkfs_partition_plan_handle* plan,
    mkfs_format_outcome* out_outcome);

#ifdef __cplusplus
}
#endif

#endif
