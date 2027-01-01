#include <mkfs/format.h>

#include <string.h>

mkfs_status mkfs_format_disk_with_plan(
    byteio* disk_io,
    const mkfs_format_request* request,
    const mkfs_partition_plan_handle* plan,
    mkfs_format_outcome* out_outcome)
{
    const mkfs_partition_layout* planned_layout;
    mkfs_filesystem_request filesystem_request;
    mkfs_partition_io partition;
    mkfs_status status;

    if (out_outcome == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_outcome, 0, sizeof(*out_outcome));
    if (!byteio_is_valid(disk_io) || (request == NULL) || (plan == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    planned_layout = mkfs_partition_plan_handle_layout(plan);
    if (planned_layout == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    if ((planned_layout->kind != request->partition_kind) ||
        (planned_layout->sector_size != request->sector_size) ||
        (planned_layout->align_sectors != request->align_sectors) ||
        (planned_layout->disk_size_bytes != disk_io->size_bytes)) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_PLAN;
        return MKFS_STATUS_LAYOUT_ERROR;
    }
    out_outcome->layout = *planned_layout;

    status = mkfs_filesystem_validate_image_size(request->filesystem, disk_io->size_bytes);
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_VALIDATE;
        return status;
    }

    memset(&partition, 0, sizeof(partition));
    status = mkfs_partition_open_planned(disk_io, plan, &partition);
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_OPEN_PARTITION;
        return status;
    }

    filesystem_request.kind = request->filesystem;
    filesystem_request.sector_size = out_outcome->layout.sector_size;
    filesystem_request.align_sectors = out_outcome->layout.align_sectors;
    filesystem_request.partition_start_lba = out_outcome->layout.partition_first_lba;
    status = mkfs_filesystem_format(&partition.io, &filesystem_request, &out_outcome->filesystem);
    mkfs_partition_close(&partition);
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_FORMAT_PARTITION;
        return status;
    }

    status = mkfs_partition_write_table_planned(
        disk_io,
        plan,
        out_outcome->filesystem.mbr_partition_type);
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_WRITE_PARTITION_TABLE;
        return status;
    }

    status = mkfs_status_from_byteio(byteio_flush(disk_io));
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_FLUSH_DISK;
        return status;
    }
    out_outcome->failed_step = MKFS_FORMAT_STEP_NONE;
    return MKFS_STATUS_OK;
}

mkfs_status mkfs_format_disk(
    byteio* disk_io,
    const mkfs_format_request* request,
    mkfs_format_outcome* out_outcome)
{
    mkfs_partition_request partition_request;
    mkfs_partition_plan_handle* plan = NULL;
    mkfs_status status;

    if (out_outcome == NULL) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_outcome, 0, sizeof(*out_outcome));
    if (!byteio_is_valid(disk_io) || (request == NULL)) {
        return MKFS_STATUS_INVALID_ARGUMENT;
    }

    partition_request.kind = request->partition_kind;
    partition_request.sector_size = request->sector_size;
    partition_request.align_sectors = request->align_sectors;
    status = mkfs_partition_plan_prepare(disk_io->size_bytes, &partition_request, &plan);
    if (status != MKFS_STATUS_OK) {
        out_outcome->failed_step = MKFS_FORMAT_STEP_PLAN;
        return status;
    }
    status = mkfs_format_disk_with_plan(disk_io, request, plan, out_outcome);
    mkfs_partition_plan_destroy(plan);
    return status;
}
