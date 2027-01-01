#ifndef YUMEDISK_MKFS_PARTITION_H
#define YUMEDISK_MKFS_PARTITION_H

#include "status.h"

#include <byteio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum mkfs_partition_kind {
    MKFS_PARTITION_INVALID = 0,
    MKFS_PARTITION_GPT = 1,
    MKFS_PARTITION_MBR = 2
} mkfs_partition_kind;

typedef struct mkfs_partition_request {
    mkfs_partition_kind kind;
    uint32_t sector_size;
    uint32_t align_sectors;
} mkfs_partition_request;

typedef struct mkfs_partition_layout {
    mkfs_partition_kind kind;
    uint32_t sector_size;
    uint32_t align_sectors;
    uint64_t disk_size_bytes;
    uint64_t total_sectors;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t partition_first_lba;
    uint64_t partition_last_lba;
    uint64_t partition_sector_count;
    uint64_t partition_offset_bytes;
    uint64_t partition_size_bytes;
    uint64_t gpt_primary_header_lba;
    uint64_t gpt_primary_entries_lba;
    uint64_t gpt_backup_entries_lba;
    uint64_t gpt_backup_header_lba;
    uint32_t gpt_entry_count;
    uint32_t gpt_entry_size;
    uint32_t gpt_entry_sectors;
} mkfs_partition_layout;

/*
 * A bounded ByteIO view over one planned partition. io maps [0, size_bytes)
 * onto the whole-disk partition range. The view borrows the disk ByteIO and
 * does not own or close it. Call mkfs_partition_close after the last access.
 */
typedef struct mkfs_partition_io {
    byteio io;
} mkfs_partition_io;

const char* mkfs_partition_kind_name(mkfs_partition_kind kind);

/* Opaque immutable plan created by mkfs_partition_plan_prepare. */
typedef struct mkfs_partition_plan_handle mkfs_partition_plan_handle;

/* Plan GPT/MBR layout without writing to any disk. The caller owns this
 * layout. Open and table write re-plan and compare every field before I/O.
 * Use a plan handle below to reuse one computation across both calls. */
mkfs_status mkfs_partition_plan(
    uint64_t disk_size_bytes,
    const mkfs_partition_request* request,
    mkfs_partition_layout* out_layout);

/* Build one validated immutable plan for a complete formatting operation. */
mkfs_status mkfs_partition_plan_prepare(
    uint64_t disk_size_bytes,
    const mkfs_partition_request* request,
    mkfs_partition_plan_handle** out_plan);

/* Release a plan handle; the layout remains valid only while the handle lives. */
void mkfs_partition_plan_destroy(mkfs_partition_plan_handle* plan);

/* Borrow the read-only view until destroy. Modification invalidates the view
 * for planned open and table write; neither operation uses it for I/O. */
const mkfs_partition_layout* mkfs_partition_plan_handle_layout(
    const mkfs_partition_plan_handle* plan);

/* Open a bounded partition ByteIO over disk_io using a planned layout. */
mkfs_status mkfs_partition_open(
    byteio* disk_io,
    const mkfs_partition_layout* layout,
    mkfs_partition_io* out_partition);

/* Open using an immutable plan; rejects if disk capacity differs from the plan. */
mkfs_status mkfs_partition_open_planned(
    byteio* disk_io,
    const mkfs_partition_plan_handle* plan,
    mkfs_partition_io* out_partition);

/* Release the mapping context and invalidate the partition view. */
void mkfs_partition_close(mkfs_partition_io* partition);

/* Write the partition table after the partition content is complete. */
mkfs_status mkfs_partition_write_table(
    byteio* disk_io,
    const mkfs_partition_layout* layout,
    uint8_t mbr_partition_type);

/* Write the table using an immutable plan and its recorded geometry. */
mkfs_status mkfs_partition_write_table_planned(
    byteio* disk_io,
    const mkfs_partition_plan_handle* plan,
    uint8_t mbr_partition_type);

#ifdef __cplusplus
}
#endif

#endif
