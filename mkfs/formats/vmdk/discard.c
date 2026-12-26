#include "internal.h"

#include <stdint.h>

static img_status vmdk_discard_parent_read(
    void* user,
    uint64_t offset,
    void* data,
    size_t length)
{
    return vmdk_disk_read_internal(
        (const vmdk_disk*)user,
        offset,
        data,
        length);
}

img_status vmdk_file_discard_range(
    img_io* io,
    uint64_t offset,
    uint64_t length)
{
    vmdk_disk* disk;
    img_status status;
    uint64_t remaining;
    uint64_t current;
    uint32_t index;

    status = vmdk_get_disk(io, &disk);
    if (status != IMG_STATUS_OK) {
        return status;
    }
    if (disk->read_only != 0) {
        return IMG_STATUS_UNSUPPORTED;
    }
    if (disk->write_broken != 0) {
        return IMG_STATUS_IO_ERROR;
    }
    if ((disk->extent_count == 0U) || (disk->extents == NULL)) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    for (index = 0U; index < disk->extent_count; ++index) {
        if (disk->extents[index].is_sparse == 0) {
            return IMG_STATUS_UNSUPPORTED;
        }
    }
    if (length == 0U) {
        return IMG_STATUS_OK;
    }
    if ((offset > disk->size_bytes) ||
        (length > (disk->size_bytes - offset))) {
        return IMG_STATUS_INVALID_ARGUMENT;
    }

    remaining = length;
    current = offset;
    for (index = 0U; (index < disk->extent_count) && (remaining > 0U); ++index) {
        vmdk_extent* extent = &disk->extents[index];
        uint64_t extent_start;
        uint64_t extent_bytes;
        uint64_t extent_end;
        uint64_t local_offset;
        uint64_t available;
        uint64_t chunk;

        if (extent->size_sectors > (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE)) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        if ((extent->start_sector >
             (UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE)) ||
            (extent->start_sector >
             ((UINT64_MAX / (uint64_t)VMDK_SECTOR_SIZE) -
              extent->size_sectors))) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        extent_start = extent->start_sector * (uint64_t)VMDK_SECTOR_SIZE;
        extent_bytes = extent->size_sectors * (uint64_t)VMDK_SECTOR_SIZE;
        extent_end = extent_start + extent_bytes;
        if (current >= extent_end) {
            continue;
        }
        if (current < extent_start) {
            return IMG_STATUS_LAYOUT_ERROR;
        }
        local_offset = current - extent_start;
        available = extent_bytes - local_offset;
        chunk = (remaining < available) ? remaining : available;
        status = vmdk_sparse_discard_with_parent(
            &extent->host,
            &extent->sparse,
            local_offset,
            chunk,
            extent_start,
            (disk->parent != NULL) ? vmdk_discard_parent_read : NULL,
            disk->parent);
        if (status != IMG_STATUS_OK) {
            return status;
        }
        current += chunk;
        remaining -= chunk;
    }
    if (remaining != 0U) {
        return IMG_STATUS_LAYOUT_ERROR;
    }
    return vmdk_disk_note_write(disk);
}
