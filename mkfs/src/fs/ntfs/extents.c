#include "ntfs_format_internal.h"

uint64_t ntfs_extent_offset_bytes(const ntfs_plan* plan, const ntfs_extent* extent) {
    return extent->lcn * (uint64_t)plan->cluster_size;
}

uint64_t ntfs_extent_allocated_size(const ntfs_plan* plan, const ntfs_extent* extent) {
    return (uint64_t)extent->cluster_count * (uint64_t)plan->cluster_size;
}

static mkfs_status zero_extent(byteio* volume_file, const ntfs_plan* plan, const ntfs_extent* extent) {
    return mkfs_status_from_byteio(byteio_fill_range(
        volume_file,
        ntfs_extent_offset_bytes(plan, extent),
        (uint64_t)extent->cluster_count * (uint64_t)plan->cluster_size,
        0U
    ));
}

mkfs_status ntfs_write_extent_contents(
    byteio* volume_file,
    const ntfs_plan* plan,
    const ntfs_extent* extent,
    const void* data,
    size_t data_size) {
    mkfs_status status = zero_extent(volume_file, plan, extent);

    if (status != MKFS_STATUS_OK) {
        return status;
    }
    if ((data == NULL) || (data_size == 0U)) {
        return MKFS_STATUS_OK;
    }
    return mkfs_status_from_byteio(byteio_write_at(volume_file, ntfs_extent_offset_bytes(plan, extent), data, data_size));
}
